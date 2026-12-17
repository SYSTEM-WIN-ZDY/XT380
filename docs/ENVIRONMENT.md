# Environment variables

XJ380 stores persistent native environment variables in UTF-8 text files:

| File | Scope |
| --- | --- |
| `/system/system.env` | System defaults |
| `/users/<username>/user.env` | Account overrides |

The system file's location is an explicit product requirement. It is separate
from the general `/config` convention. Rebuilding an image does not replace
configuration files on an existing installation.

## Text format

```text
# Comment and blank lines are accepted.
EDITOR=/apps/builtin/texter/texter.elf
MESSAGE="A value with spaces"
EMPTY=
PATH=/users/alice/bin:/usr/bin:/bin
```

Names are case sensitive and use `[A-Za-z_][A-Za-z0-9_]*`. Values may contain
`=`, UTF-8, quotes, and escaped characters. Both LF and CRLF are accepted, as
is a leading UTF-8 BOM. An optional `export ` prefix is accepted. Single quotes
preserve literal characters; outside single quotes a backslash escapes the
next character. An unquoted `#` after whitespace starts a comment.

Files contain data: `$NAME`, `${NAME}`, backticks and `$(...)` are not evaluated
while loading them. A value cannot span physical lines. Limits are 64 KiB per
file/merged environment, 256 distinct names, and 4096 bytes per complete
`NAME=VALUE` entry including its NUL terminator.

Later assignments in a file replace earlier ones. Account assignments replace
system assignments, including empty values. An account PATH replaces the
entire system PATH. Deleting an account assignment reveals the corresponding
system default. An invalid or unreadable file keeps the last valid snapshot;
the serial diagnostic identifies the file, line when available, and error.
Missing files are empty layers. Minimal compiled defaults remain available
before login and when no valid snapshot has been loaded.

The image and installer stage a default system file. Final image staging adds
the actual directories containing installed ELF/EPF applications and scripts
to PATH. A new account receives a commented `user.env`; existing files,
including deliberately empty files, are preserved.

## Applications and compatibility

The existing `main(argc, argv, envp)`, native entry registers and initial stack
layout are retained. Each process owns its launch environment; XAPI initializes
`environ` before entering application code. Threads belong to the process;
reloading files does not replace live applications' environment pointers.

New native ELF files carry an XJ380 ABI note, preserved when stripping symbols.
Older files retain a fallback for their `xapi_start` entry or the original
`_start` jump stub. GNU's ELF OSABI value alone cannot distinguish Linux from
native GNU-linked applications; native entry points continue to receive envp
in RDX, while the Linux dynamic loader receives its required zero value.

`xapi_RunArgs(path, argv)` retains its Visitor launch policy and account-default
environment behavior. `xapi_SpawnInherited` retains its identity/environment
inheritance behavior. The additive `xapi_RunEnv(path, argv, envp)` uses the same
Visitor policy as `xapi_RunArgs` while copying an explicit environment. Passing
NULL selects the legacy default; passing an array containing only NULL selects
an empty environment. Environment propagation never grants the child its
parent's additional permissions.

`xapi_GetEnvironment(buffer, capacity, reload)` returns packed NUL-terminated
`NAME=VALUE` strings with one additional NUL. A NULL buffer queries the required
size. `reload != 0` checks the source files immediately; a short buffer returns
`-ERANGE`. The snapshot belongs to the calling process's account, even after
the desktop switches accounts.

Linux `execve` uses exactly its supplied vector; NULL is an empty environment.
Legacy native NULL-envp exec calls continue to select account defaults. Native
callers that need runtime modifications should pass `environ` explicitly.

## Native command shell

The native shell supports `env`, `env reload`, `export NAME=value`,
`unset NAME`, `echo`, `$NAME` and `${NAME}` expansion. Single quotes suppress
expansion; double quotes preserve spaces; backslashes escape characters and
quoted segments can be concatenated. It bounds argument counts and expanded
text, and reports malformed quotes or overflow. It does not implement command
substitution, globbing, pipelines or a complete POSIX shell language.

`export` and `unset` affect the current shell and its subsequent children.
Edit the persistent files for future sessions. `env reload` explicitly resets
the shell to its account snapshot after successfully reading the source files.

Builtins match exact names. Commands containing `/` use the supplied filename.
Bare commands search PATH from left to right. Within each directory the shell
tries the exact filename, `.elf`, `.epf`, then `.sh`. Supplying a supported
suffix requests that exact name. Earlier directories take priority over later
directories regardless of suffix. Empty PATH components denote the current
directory; PATH is not searched recursively. Three historical aliases
(`xarchive`, `taskmgr`, `nut`) remain fallbacks for older installations.

ELF and EPF execute through their existing loaders. Scripts use their shebang
interpreter and preserve arguments. Native `.sh` text without a shebang uses
`/bin/sh`, falling back to `/usr/bin/bash` in the minimal image. The script's
directory remains its ordinary application data directory; invoking an
interpreter does not inherit the launching shell's broader file permissions.
Linux runtime library directories are public for reads. A private writable
mapping of a regular library needs read access because relocations change only
the process's copy; shared writable mappings and device mappings retain their
ordinary write-permission checks.

## Linux environment synchronization

Control Center → Settings → Console configures
`linux_env_sync_interval_seconds` in the account's existing `settings.json`.
The default is 120 seconds (two minutes), with an integer range of 1–86400.
The background worker observes interval edits on its next one-second service
pass, independently of whether Control Center or a terminal remains open.
It checks a newly encountered account immediately, then checks source contents
at that account's interval. A manual native reload publishes changed values
on the next service pass. Failed publication retries use the configured interval.

For each encountered account the worker writes `.xj380-env.0` and
`.xj380-env.1` beneath `/users/<username>`. These are derived data, not shell
scripts. Matching header/footer generations identify complete versions; the
previous complete slot survives interrupted writes, including on FAT. Bash
captures each candidate once and chooses the newest complete version.

The bridge adds one marked hook to the account's `.bashrc` and `.profile`,
preserving their existing contents. `/etc/profile.d/xj380-env.sh` provides a
Bash login hook, and busyterm's trusted rcfile loads the bridge before the
user's `.bashrc`. The existing readiness pipe and rescue-shell policy remain
unchanged. Busyterm binds the bridge to the authenticated account, even when
HOME has a custom value, and identifies variables inherited from native code.
The bridge's `XJ380_ENV_HOME`, `XJ380_ENV_FILE`, `XJ380_NATIVE_KEYS` and
`__xj380_*` control variables are excluded from imports.

Linux variables take priority, including explicitly empty values and PATH.
The bridge records values it imported. A later synchronization updates or
removes a managed variable only while its value still matches the last import.
A Linux-side change or unset gives Linux ownership. Native source files are
never changed by this merge. Existing PROMPT_COMMAND strings/arrays are
preserved; an additional hook applies new generations at the next prompt.
New shells import on startup; already running ordinary programs retain their
own environment, and their future children inherit it normally.

## Verification

```sh
python3 -m unittest discover -s tests -p test_environment.py -v
python3 -m unittest discover -s tests -p test_permissions.py -v
python3 -m unittest discover -s tests -p test_process_launch.py -v
python3 -m unittest discover -s tests -p test_control_center_singleton.py -v
python3 -m unittest discover -s tests -p test_thread_preparation.py -v
python3 -m unittest discover -s tests -p test_busyterm_shell.py -v
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja all -j4
python3 tests/run_environment_qemu.py --artifact-dir /tmp/xj380-environment-evidence
```

The QEMU runner builds a disposable image and fixture application. It uses
ordinary password login, the production native shell and busyterm, and real
ELF/EPF/script execution. It checks explicit/empty/legacy environments, omitted
suffixes, automatic polling, Linux conflicts, and saving the interval through
the Control Center's Console page. It never modifies the existing `XJ380.img`.
