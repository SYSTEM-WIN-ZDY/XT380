"""Run production .env parsing, native PATH lookup, and the Bash merge bridge."""
import os
import importlib.util
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def without_includes(text):
    return re.sub(r"^#(?:include|pragma).*\n", "", text, flags=re.M)


class EnvironmentTests(unittest.TestCase):
    def test_private_library_mapping_requires_read_but_shared_and_device_writes_do_not(self):
        vfs = (ROOT / "OpenXJ380/driver/fs/vfs/vfs.cpp").read_text()
        function = vfs[vfs.index("void *vfs_map("):vfs.index("vfs_node_t vfs_node_alloc(")]
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#define unlikely(value) (value)
#define callbackof(node, operation) node->operation
enum { file_none=1, file_dir=2, file_device=4, PROT_READ=1, PROT_WRITE=2, MAP_SHARED=1, MAP_PRIVATE=2,
       IME_FILE_READ=1, IME_FILE_WRITE=2, IME_FILE_READ_WRITE=3 };
struct Node { unsigned type; void *handle; void *(*map)(void *, void *, uint64_t, uint64_t, uint64_t, uint64_t); };
using vfs_node_t=Node *;
static bool readable=true, writable=false;
static int checked;
static void permissions_clear_file_error() {}
static bool vfs_check_access(Node *, void *, int access)
{ checked=access; return (access == IME_FILE_READ || writable) && (access == IME_FILE_WRITE || readable); }
static void *mapped(void *, void *address, uint64_t, uint64_t, uint64_t, uint64_t) { return address; }
''' + function + r'''
int main()
{
    Node library{file_none, nullptr, mapped}, device{file_device, nullptr, mapped};
    assert(vfs_map(&library, 4096, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE, 0) == (void *)4096);
    assert(checked == IME_FILE_READ);
    assert(!vfs_map(&library, 4096, 4096, PROT_READ|PROT_WRITE, MAP_SHARED, 0));
    assert(checked == IME_FILE_READ_WRITE);
    assert(!vfs_map(&device, 4096, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE, 0));
    readable=false;
    assert(!vfs_map(&library, 4096, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE, 0));
    readable=true; writable=true;
    assert(vfs_map(&library, 4096, 4096, PROT_READ|PROT_WRITE, MAP_SHARED, 0) == (void *)4096);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-env-mapping-") as directory:
            source, binary = Path(directory) / "test.cpp", Path(directory) / "test"
            source.write_text(harness)
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True, timeout=10)

    def test_staging_path_uses_application_directories_and_preserves_configuration(self):
        spec = importlib.util.spec_from_file_location("environment_staging", ROOT / "tools/ninja_build.py")
        staging = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(staging)
        with tempfile.TemporaryDirectory(prefix="xj380-env-stage-") as directory:
            root = Path(directory)
            (root / "system").mkdir()
            config = root / "system/system.env"
            template = (ROOT / "resources/environment/system.env").read_text()
            config.write_text(template)
            for name in ("system/editor/editor.elf", "system/editor/other.epf", "custom/job/run.sh",
                         "builtin/game/game.epf", "data/readme.txt"):
                app = root / "apps" / name
                app.parent.mkdir(parents=True, exist_ok=True)
                app.touch()
            staging.stage_native_environment(root)
            entry = next(line for line in config.read_text().splitlines() if line.startswith("PATH="))
            directories = entry[5:].split(":")
            for path in ("/apps/system/editor", "/apps/custom/job", "/apps/builtin/game", "/bin", "/usr/bin"):
                self.assertEqual(directories.count(path), 1)
            self.assertNotIn("/apps/data", directories)
            custom = "# Existing installation\nPATH=/users/alice/bin\nEMPTY=\n"
            config.write_text(custom)
            staging.stage_native_environment(root)
            self.assertEqual(config.read_text(), custom)

    def test_native_elf_abi_legacy_and_stripped_note(self):
        with tempfile.TemporaryDirectory(prefix="xj380-env-elf-") as directory:
            tmp = Path(directory)
            for output, source in (("environment_api.inc", "OpenXJ380/include/user/environment.h"),
                                   ("environment_elf.inc", "OpenXJ380/kernel/user/environment_elf.cpp")):
                (tmp / output).write_text(without_includes((ROOT / source).read_text()))
            (tmp / "entry.c").write_text("void xapi_start(void) {}\nvoid other_start(void) {}\n")
            base = ["cc", "-nostdlib", "-fno-pie", "-no-pie", "-Wl,-e,xapi_start"]
            native = tmp / "native"
            legacy = tmp / "legacy"
            subprocess.run(base + [str(tmp / "entry.c"), str(ROOT / "user/xapi/arch/x86_64/crt0.S"),
                                   "-o", str(native)], check=True)
            subprocess.run(base + [str(tmp / "entry.c"), "-o", str(legacy)], check=True)
            for binary in (native, legacy):
                image = bytearray(binary.read_bytes())
                image[7] = 3  # ELFOSABI_GNU and ELFOSABI_LINUX are the same value.
                binary.write_bytes(image)
            stripped = tmp / "stripped"
            subprocess.run(["strip", "--strip-all", "-o", str(stripped), str(native)], check=True)
            wrapped = tmp / "wrapped"
            subprocess.run(["cc", "-nostdlib", "-fno-pie", "-no-pie", "-Wl,-e,_start",
                            str(tmp / "entry.c"), str(ROOT / "user/xapi/arch/x86_64/crt0.S"),
                            "-o", str(wrapped)], check=True)
            subprocess.run(["objcopy", "--remove-section", ".note.xj380.environment", str(wrapped)], check=True)
            linux = tmp / "linux"
            subprocess.run(["cc", "-nostdlib", "-fno-pie", "-no-pie", "-Wl,-e,other_start",
                            str(tmp / "entry.c"), "-o", str(linux)], check=True)
            test = tmp / "test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(tmp),
                            str(ROOT / "tests/environment_elf_harness.cpp"), "-o", str(test)], check=True)
            subprocess.run([str(test), str(native), str(legacy), str(stripped), str(wrapped), str(linux)],
                           check=True, timeout=15, env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_bash_late_first_slot_and_incomplete_update(self):
        with tempfile.TemporaryDirectory(prefix="xj380-env-slots-") as directory:
            script = r'''
set -e
export OWN=initial CONFLICT=native
__xj380_env_bootstrap=1
XJ380_NATIVE_KEYS=OWN:CONFLICT
. "$1"
CONFLICT=linux
printf '%s\n' '# XJ380 environment 1 2' OWN=second CONFLICT=changed '# end 2' > "$HOME/.xj380-env.0"
printf '%s\n' '# XJ380 environment 1 3' OWN=incomplete > "$HOME/.xj380-env.1"
__xj380_env_refresh
[[ $OWN == second && $CONFLICT == linux ]]
printf '%s\n' '# XJ380 environment 1 3' OWN=third CONFLICT=changed '# end 3' > "$HOME/.xj380-env.1"
__xj380_env_refresh
[[ $OWN == third && $CONFLICT == linux ]]
'''
            subprocess.run(["bash", "--noprofile", "--norc", "-c", script, "fixture",
                            str(ROOT / "resources/environment/bash.sh")], check=True, timeout=15,
                           env={**os.environ, "HOME": directory})

    def test_kernel_cache_account_isolation_polling_and_publication(self):
        with tempfile.TemporaryDirectory(prefix="xj380-environment-service-") as directory:
            tmp = Path(directory)
            for output, source in (
                ("environment_api.inc", "OpenXJ380/include/user/environment.h"),
                ("environment_format.inc", "OpenXJ380/kernel/user/environment_format.cpp"),
                ("environment_service.inc", "OpenXJ380/kernel/user/environment.cpp"),
            ):
                (tmp / output).write_text(without_includes((ROOT / source).read_text()))
            binary = tmp / "test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(tmp),
                            str(ROOT / "tests/environment_service_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(tmp)], check=True, timeout=20,
                           env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})
            script = r'''
set -e
. "$1"
[[ $BOTH == updated && $SYSTEM_ONLY == fast ]]
[[ $LITERAL == '$(touch /tmp/xj380-env-injection)'* ]]
[[ ! -e /tmp/xj380-env-injection ]]
'''
            subprocess.run(["bash", "--noprofile", "--norc", "-c", script, "fixture",
                            str(ROOT / "resources/environment/bash.sh")], check=True, timeout=15,
                           env={**os.environ, "HOME": str(tmp), "XJ380_ENV_FILE": str(tmp / "generated.env")})

    def test_parser_and_native_command_resolution(self):
        with tempfile.TemporaryDirectory(prefix="xj380-environment-") as directory:
            tmp = Path(directory)
            (tmp / "environment_api.inc").write_text(without_includes(
                (ROOT / "OpenXJ380/include/user/environment.h").read_text()))
            (tmp / "environment_format.inc").write_text(without_includes(
                (ROOT / "OpenXJ380/kernel/user/environment_format.cpp").read_text()))
            (tmp / "command_parse.inc").write_text(without_includes(
                (ROOT / "user/shell/command_parse.h").read_text()))
            binary = tmp / "test"
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(tmp),
                            str(ROOT / "tests/environment_format_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=20,
                           env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_bash_merge_updates_deletes_and_linux_overrides(self):
        with tempfile.TemporaryDirectory(prefix="xj380-bash-env-") as directory:
            home = Path(directory)
            bridge = ROOT / "resources/environment/bash.sh"
            first = """# XJ380 environment 1 1
OWN=old
CONFLICT=native
EMPTY=native
REMOVE=old
LOCAL=old
UNSET_LOCAL=old
# end 1
"""
            second = """# XJ380 environment 1 2
OWN=new
CONFLICT=changed
EMPTY=changed
LOCAL=changed
UNSET_LOCAL=changed
ADD=spaces = and $dollar `literal`
# end 2
"""
            (home / "first").write_text(first)
            (home / "second").write_text(second)
            script = r'''
set -e
export CONFLICT=linux EMPTY= OWN=old LOCAL=old UNSET_LOCAL=old
PROMPT_COMMAND='printf preserved >/dev/null'
XJ380_ENV_FILE=$HOME/first
__xj380_env_bootstrap=1
XJ380_NATIVE_KEYS=OWN:LOCAL:UNSET_LOCAL
. "$1"
[[ $OWN == old && $REMOVE == old && $CONFLICT == linux && -v EMPTY && $EMPTY == '' ]]
[[ ${#PROMPT_COMMAND[@]} == 2 && ${PROMPT_COMMAND[0]} == 'printf preserved >/dev/null' ]]
export LOCAL=linux-local
unset UNSET_LOCAL
XJ380_ENV_FILE=$HOME/second
__xj380_env_refresh
[[ $OWN == new && ! -v REMOVE && $CONFLICT == linux && -v EMPTY && $EMPTY == '' ]]
[[ $LOCAL == linux-local && ! -v UNSET_LOCAL && $ADD == 'spaces = and $dollar `literal`' ]]
. "$1"
[[ ${#PROMPT_COMMAND[@]} == 2 ]]
__xj380_env_refresh
[[ $OWN == new && $CONFLICT == linux ]]
bash --noprofile --norc -c '[[ $OWN == new && $ADD == "spaces = and \$dollar \`literal\`" ]]'
printf '%s\n' '# XJ380 environment 1 3' REMOVE=restored '# end 3' > "$HOME/second"
__xj380_env_refresh
[[ $REMOVE == restored && ! -v OWN ]]
'''
            subprocess.run(["bash", "--noprofile", "--norc", "-c", script, "fixture", str(bridge)],
                           check=True, timeout=15, env={**os.environ, "HOME": str(home)})


if __name__ == "__main__":
    unittest.main()
