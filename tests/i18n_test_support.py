"""Give host harnesses the production lookup and current source catalogs."""
import importlib.util
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def prepare_i18n(directory, snapshot=False):
    directory = Path(directory)
    spec = importlib.util.spec_from_file_location("host_gen_i18n", ROOT / "tools/gen_i18n.py")
    generator = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(generator)
    (directory / "host_catalog.h").write_text(generator.generate(ROOT / "translations"))
    (directory / "language.h").write_text(
        '#pragma once\n#include "' + str(ROOT / "OpenXJ380/include/user/language.h") + '"\n')
    native = (ROOT / "include/user/i18n.h").read_text().replace(
        '"../../out/i18n/catalog.h"', '"host_catalog.h"')
    (directory / "host_native_i18n.h").write_text(native)
    header = '''#pragma once
#include "host_native_i18n.h"
extern "C" inline const char *xapi_Translate(int language, const char *key, const char *fallback)
{
    return xj380_translate(language, key, fallback);
}
inline const char *xj380_tr_key_lang(int language, const char *key, const char *fallback = 0)
{
    return xj380_translate(language, key, fallback);
}
'''
    if snapshot:
        header += "inline int ui_language_snapshot() { return 0; }\n"
    path = directory / "host_i18n.h"
    path.write_text(header)
    return path


def build_i18n_object(directory):
    directory = Path(directory)
    prepare_i18n(directory)
    source = directory / "host_i18n.cpp"
    source.write_text('''#include "host_native_i18n.h"
extern "C" const char *xapi_Translate(int language, const char *key, const char *fallback)
{
    return xj380_translate(language, key, fallback);
}
''')
    output = directory / "host_i18n.o"
    subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-fPIC", "-c", str(source), "-o", str(output)],
                   check=True, timeout=30)
    return output
