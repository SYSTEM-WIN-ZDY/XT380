// SPDX-License-Identifier: Apache-2.0
// Java source-file entry point: keep the upstream Minecraft and LWJGL JARs intact.
import java.io.InputStream;
import java.lang.reflect.InvocationTargetException;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.PosixFilePermission;
import java.util.ArrayList;
import java.util.EnumSet;
import java.util.List;
import java.util.Properties;
import java.util.Set;

final class Xj380MinecraftClient
{
    private static final String VERSION = "1.20.4";
    private static final Path INSTALL = Path.of("/usr/share/minecraft-client/1.20.4");

    private static void require(boolean condition, String message)
    {
        if (!condition) throw new IllegalArgumentException(message);
    }

    private static String value(String[] args, int index, String option)
    {
        require(index < args.length && !args[index].isEmpty(), "Missing value for " + option);
        return args[index];
    }

    private static String credential(Properties session, String key)
    {
        String value = session.getProperty(key, "");
        require(!value.isEmpty() && value.length() <= 8192 &&
                value.chars().noneMatch(c -> c < 33 || c == 127), "Invalid session field: " + key);
        return value;
    }

    private static Properties session(Path path) throws Exception
    {
        require(path.isAbsolute(), "The session file must have an absolute path");
        require(Files.isRegularFile(path, LinkOption.NOFOLLOW_LINKS) && Files.size(path) <= 16384,
                "Provide an existing authenticated session file, or choose the explicit Demo shortcut");
        Set<PosixFilePermission> allowed = EnumSet.of(PosixFilePermission.OWNER_READ,
                                                     PosixFilePermission.OWNER_WRITE);
        Set<PosixFilePermission> permissions = Files.getPosixFilePermissions(path);
        require(permissions.contains(PosixFilePermission.OWNER_READ) && allowed.containsAll(permissions) &&
                Files.isReadable(path),
                "The session file must be owner-only (chmod 600)");
        Properties properties = new Properties();
        try (InputStream stream = Files.newInputStream(path))
        {
            properties.load(stream);
        }
        for (String key : properties.stringPropertyNames())
            require(Set.of("username", "uuid", "accessToken", "xuid", "clientId").contains(key),
                    "Unsupported session field");
        require(credential(properties, "username").matches("[A-Za-z0-9_]{1,16}"), "Invalid profile name");
        String uuid = credential(properties, "uuid").replace("-", "");
        require(uuid.matches("[0-9a-fA-F]{32}"), "Invalid profile UUID");
        properties.setProperty("uuid", uuid);
        credential(properties, "accessToken");
        return properties;
    }

    private static void add(List<String> args, String name, String value)
    {
        args.add(name);
        args.add(value);
    }

    private static boolean createPerformanceDefaults(Path directory) throws Exception
    {
        Path options = directory.resolve("options.txt");
        byte[] defaults = ("version:3700\n" +
                           "renderDistance:2\n" +
                           "simulationDistance:5\n" +
                           "graphicsMode:0\n" +
                           "renderClouds:\"false\"\n" +
                           "ao:false\n" +
                           "entityShadows:false\n" +
                           "particles:2\n" +
                           "biomeBlendRadius:0\n" +
                           "entityDistanceScaling:0.5\n" +
                           "enableVsync:false\n" +
                           "maxFps:260\n").getBytes(StandardCharsets.UTF_8);
        try
        {
            Files.write(options, defaults, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE);
            return true;
        }
        catch (FileAlreadyExistsException ignored)
        {
            // Existing player preferences remain under Minecraft's control.
            return false;
        }
    }

    private static void run(String[] args) throws Throwable
    {
        String platform = System.getenv().getOrDefault("MINECRAFT_CLIENT_BACKEND", "x11");
        String platformHint = switch (platform)
        {
            case "x11" -> "GLFW_PLATFORM_X11";
            case "wayland" -> "GLFW_PLATFORM_WAYLAND";
            default -> throw new IllegalArgumentException("MINECRAFT_CLIENT_BACKEND must be x11 or wayland");
        };
        boolean demo = false, plan = false;
        Path home = Path.of(System.getProperty("user.home"));
        Path directory = home.resolve(".local/share/minecraft/" + VERSION);
        Path credentials = home.resolve(".config/xj380/minecraft/session.properties");
        boolean explicitSession = false;
        String width = platform.equals("wayland") ? "640" : "854";
        String height = "480", world = null;
        boolean widthExplicit = false;
        Set<String> seen = new java.util.HashSet<>();
        for (int i = 0; i < args.length; ++i)
        {
            String option = args[i];
            require(seen.add(option), "Duplicate launcher option");
            switch (option)
            {
                case "--demo": demo = true; break;
                case "--plan": plan = true; break;
                case "--game-directory": directory = Path.of(value(args, ++i, option)); break;
                case "--session-file":
                    credentials = Path.of(value(args, ++i, option));
                    explicitSession = true;
                    break;
                case "--width": width = value(args, ++i, option); widthExplicit = true; break;
                case "--height": height = value(args, ++i, option); break;
                case "--quick-play-singleplayer": world = value(args, ++i, option); break;
                default: throw new IllegalArgumentException("Unsupported launcher option");
            }
        }
        require(!demo || !explicitSession, "Choose either Demo or an authenticated session");
        require(directory.isAbsolute(), "The game directory must have an absolute path");
        directory = directory.normalize();
        require(!directory.startsWith(INSTALL), "Game data must be outside the installed client");
        for (String size : List.of(width, height))
            require(size.matches("[0-9]{3,4}") && Integer.parseInt(size) >= 240 &&
                    Integer.parseInt(size) <= 8192, "Window dimensions must be 240..8192");
        if (world != null) require(!world.isEmpty() && !world.equals(".") && !world.equals("..") &&
                world.chars().noneMatch(c -> c < 32 || c == 127 || c == '/' || c == '\\'),
                "Quick-play world must be a single saved-world directory name");
        Properties profile = demo ? new Properties() : session(credentials);
        if (plan)
        {
            // Do not print the profile name, UUID, session path or bearer token.
            System.out.println("MINECRAFT_CLIENT17_PLAN version=" + VERSION + " platform=" + platform + " demo=" + demo +
                               " width=" + width + " height=" + height + " quick_play=" + (world != null));
            return;
        }
        Files.createDirectories(directory);
        directory = directory.toRealPath();
        require(!directory.startsWith(INSTALL), "Game data must be outside the installed client");
        if (createPerformanceDefaults(directory) && !widthExplicit) width = "640";
        Path natives = Files.createDirectories(directory.resolve(".xj380/natives"));
        Files.setPosixFilePermissions(natives, EnumSet.of(PosixFilePermission.OWNER_READ,
                PosixFilePermission.OWNER_WRITE, PosixFilePermission.OWNER_EXECUTE));
        for (String key : List.of("org.lwjgl.system.SharedLibraryExtractPath", "jna.tmpdir",
                                 "io.netty.native.workdir"))
            System.setProperty(key, natives.toString());
        Class<?> glfw = Class.forName("org.lwjgl.glfw.GLFW");
        glfw.getMethod("glfwInitHint", int.class, int.class).invoke(null,
                glfw.getField("GLFW_PLATFORM").getInt(null), glfw.getField(platformHint).getInt(null));
        List<String> game = new ArrayList<>();
        add(game, "--version", VERSION);
        add(game, "--versionType", "release");
        add(game, "--gameDir", directory.toString());
        add(game, "--assetsDir", INSTALL.resolve("assets").toString());
        add(game, "--assetIndex", "12");
        add(game, "--width", width);
        add(game, "--height", height);
        if (demo)
        {
            // Official built-in demo only; this never fabricates a licensed account.
            game.add("--demo");
            add(game, "--username", "DemoPlayer");
            add(game, "--accessToken", "");
            add(game, "--userType", "legacy");
        }
        else
        {
            for (String key : List.of("username", "uuid", "accessToken"))
                add(game, "--" + key, profile.getProperty(key));
            add(game, "--userType", "msa");
            if (profile.containsKey("xuid")) add(game, "--xuid", credential(profile, "xuid"));
            if (profile.containsKey("clientId")) add(game, "--clientId", credential(profile, "clientId"));
        }
        if (world != null) add(game, "--quickPlaySingleplayer", world);
        System.out.println("MINECRAFT_CLIENT17_START version=" + VERSION + " platform=" + platform + " demo=" + demo +
                           " pid=" + ProcessHandle.current().pid());
        try
        {
            Class.forName("net.minecraft.client.main.Main").getMethod("main", String[].class)
                    .invoke(null, (Object)game.toArray(new String[0]));
        }
        catch (InvocationTargetException failure)
        {
            throw failure.getCause();
        }
    }

    public static void main(String[] args) throws Throwable
    {
        try
        {
            run(args);
        }
        catch (IllegalArgumentException failure)
        {
            System.err.println("Minecraft launcher: " + failure.getMessage());
            System.exit(2);
        }
    }
}
