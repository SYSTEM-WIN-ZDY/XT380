"""Exercise production account persistence and RSA/PBKDF2 with a host VFS."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ("asn1parse", "asn1write", "bignum", "bignum_core", "bignum_mod", "bignum_mod_raw", "constant_time", "hmac_drbg",
           "md", "oid", "pkcs5", "platform", "platform_util", "rsa", "rsa_alt_helpers", "sha256")


class AuthenticationTests(unittest.TestCase):
    def test_control_center_password_modal(self):
        with tempfile.TemporaryDirectory(prefix="xj380-account-ui-") as directory:
            work = Path(directory)
            for name in ("xauth.h", "xpaint.h", "xime.h", "permission_types.h"):
                (work / name).write_bytes((ROOT / "user/xapi/include" / name).read_bytes())
            catalog = json.loads((ROOT / "translations/zh_CN/ctrlmenu.json").read_text())
            mappings = "\n".join("if (!strcmp(key, " + json.dumps(key) + ")) return " + json.dumps(value, ensure_ascii=False) + ";"
                                  for key, value in catalog.items())
            (work / "cm_catalog.inc").write_text("static const char *xj380_tr_key_lang(int, const char *key) {\n" + mappings + "\nreturn key;\n}\n")
            source = (ROOT / "user/ctrlmenu/cm_account.cpp").read_text()
            (work / "cm_account_production.inc").write_text(re.sub(r"^#include.*$", "", source, flags=re.M))
            binary = work / "account-ui-test"
            subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                            str(ROOT / "tests/cm_account_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_production_authentication_and_legacy_migration(self):
        with tempfile.TemporaryDirectory(prefix="xj380-auth-") as directory:
            work = Path(directory)
            for name in ("xauth.h", "user/auth_store.h", "user/auth_crypto.h", "user/permission_types.h"):
                (work / Path(name).name).write_bytes((ROOT / "OpenXJ380/include" / name).read_bytes())
            for name in ("auth_crypto", "user_auth"):
                source = (ROOT / f"OpenXJ380/kernel/user/{name}.cpp").read_text()
                (work / f"{name}_production.inc").write_text(re.sub(r"^#include.*$", "", source, flags=re.M))
            activation = (ROOT / "OpenXJ380/kernel/user/user.cpp").read_text()
            start = activation.index("static int activate_account(")
            end = activation.index("void init_user()", start)
            (work / "auth_activation_production.inc").write_text(activation[start:end])
            flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie",
                     "-I", str(work), "-I", str(ROOT / "third_party/mbedtls-src/include"),
                     '-DMBEDTLS_CONFIG_FILE="' + str(ROOT / "OpenXJ380/include/user/auth_mbedtls_config.h") + '"']
            objects = []
            for name in SOURCES:
                obj = work / (name + ".o")
                subprocess.run(["cc", "-std=c11", *flags, "-c",
                                str(ROOT / f"third_party/mbedtls-src/library/{name}.c"), "-o", str(obj)], check=True)
                objects.append(str(obj))
            binary = work / "auth-test"
            subprocess.run(["g++", "-std=c++17", *flags, "-Wall", "-Wextra", "-Werror", "-no-pie", "-pthread",
                            str(ROOT / "tests/auth_harness.cpp"), *objects, "-o", str(binary)], check=True)
            env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"}
            result = subprocess.run([str(binary)], env=env, check=True, capture_output=True, text=True, timeout=120)
            expected = hashlib.pbkdf2_hmac("sha256", b"test-password", b"B" * 32, 600000).hex()
            self.assertEqual(result.stdout.splitlines()[0], expected)
            self.assertIn("recovery: passed", result.stdout)
            subprocess.run([str(binary), "entropy-failure"], env=env, check=True, timeout=15)

    def test_protocol_copies(self):
        paths = ("include/xauth.h", "OpenXJ380/include/xauth.h", "user/xapi/include/xauth.h",
                 "OpenXJ380/user/xapi/include/xauth.h")
        self.assertEqual(len({(ROOT / path).read_bytes() for path in paths}), 1)


if __name__ == "__main__":
    unittest.main()
