# Minecraft Java 1.20.4 runtime

The optional standalone server is the unchanged Mojang distribution identified
by `runtime.lock.json`. The launcher uses the existing explicit OpenJDK 17
compatibility profile. Neither Minecraft nor its bundled implementations are
linked into the kernel, modules, XAPI or proprietary native applications.

The original JAR retains its bundled libraries, notices and licenses. The game
software is governed by the Minecraft EULA; it is not relicensed under the
project's source license. The runtime fetcher keeps the upstream JAR in a local
cache. Do not commit the JAR, client accounts, player data or worlds to Git.

- Official release: https://www.minecraft.net/en-us/article/minecraft-java-edition-1-20-4
- Official metadata: https://piston-meta.mojang.com/v1/packages/417a1afaf3fc8a3c35e573e9d3c76a90a7fc7330/1.20.4.json
- Terms: https://www.minecraft.net/en-us/eula

Instances keep `eula.txt`, `server.properties`, logs, unpacked runtime libraries
and worlds in their own user data directory. Installing the optional runtime
does not accept terms or start a server.

The dedicated launcher fixes its initial heap to the requested maximum by
default (2 GiB) and enables AlwaysPreTouch, paying the initial page-touch
cost during startup. MINECRAFT_INITIAL_HEAP can select a smaller initial
heap; MINECRAFT_MAX_HEAP retains its existing meaning. Serial GC and
uncompressed references remain selected by the generic java17 profile.
Original JDK and server bytes are unchanged. This configuration was
measured in two same-seed region generation/reload/save/stop trials on
the accepted kernel; see docs/MINECRAFT17.md for results and limits.
