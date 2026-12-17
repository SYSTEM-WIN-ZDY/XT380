# Minecraft Linux system-information runtime

Minecraft 1.20.4 includes OSHI 6.4.5 and JNA. Their Linux device queries load
`libudev` dynamically; this dependency is not in the game JAR's ELF dependency
graph. The optional client image installs the existing reviewed libudev-zero
1.0.3 implementation at commit `ee32ac5f6494047b9ece26e7a5920650cdf46655`.

`system-runtime.lock.json` pins the upstream archive, every compiled source
file, compiler options, resulting shared object, and ISC license text. The
source and build recipe match the previously reviewed VS Code system library.
The client stages the exact reviewed `libudev.so.1` artifact stored alongside
this notice. The shared helper verifies the source archive and audited source
members. The VS Code acceptance profile and its other libraries are not installed.

The client artifact differs from the old VS Code pin. The client lock
records its own hash after two independent builds, inspection
of all 76 declared API exports, the version definition and ELF dependencies,
and a host library-load/enumeration check. Existing differing libraries cause
staging to stop without replacing them. The VS Code lock is unchanged.

The original `LICENSE` is installed beside this notice. The selected sources
are ISC licensed. The shared object is an unchanged, dynamically replaceable
Linux user-space library with a single `libc.so.6` dependency. It is not linked
into the XJ380 kernel, modules, XAPI, or native applications. No eudev/systemd
implementation is imported.

Both `libudev.so.1` and the JNA lookup name `libudev.so` contain identical
reviewed bytes. The ext4 image and installer system payload use the same
staging function when `IMAGE_MINECRAFT_CLIENT17=1`.

The library reads the guest's actual device information. It does not synthesize
hardware or frequency values. Installing and validating the DSO proves only
the native dependency closure; device enumeration, OSHI behavior, gameplay,
and frame rates still require real guest validation.
