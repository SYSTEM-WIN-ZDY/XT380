"""Check persisted identities, incremental catalogs and actual freestanding lookup."""
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("gen_i18n", ROOT / "tools/gen_i18n.py")
GEN = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GEN)


class I18nTests(unittest.TestCase):
    def test_complete_locale_files_preserve_formats_and_concatenation(self):
        for source in GEN.translation_directories(ROOT / "translations"):
            reference_files = GEN.language_files(source, "en_US")
            for reference_file in reference_files:
                reference = json.loads(reference_file.read_text(encoding="utf-8"),
                                       object_pairs_hook=GEN.unique_object)
                for language in GEN.LANGUAGES:
                    translated_file = (source / (language + ".json") if reference_file.parent == source else
                                       source / language / reference_file.name)
                    with self.subTest(file=str(translated_file)):
                        translated = json.loads(translated_file.read_text(encoding="utf-8"),
                                                object_pairs_hook=GEN.unique_object)
                        self.assertEqual(set(reference), set(translated))
                        for key, value in translated.items():
                            self.assertIsInstance(value, str)
                            self.assertTrue(value)
                            self.assertNotIn("\0", value)
                            if language in ("zh_CN", "en_US"):
                                continue
                            self.assertEqual(value.count("\n"), reference[key].count("\n"), key)
                            edges = lambda text: (re.match(r"^\s*", text)[0], re.search(r"\s*$", text)[0])
                            self.assertEqual(edges(value), edges(reference[key]), key)
                            # The user's protected desktop sample deliberately
                            # changes date padding while retaining all argument types.
                            if language == "zh_MS" and key == "desktop.date.format":
                                self.assertEqual(GEN.signature(value), GEN.signature(reference[key]), key)
                            else:
                                formats = lambda text: [match[0] for match in GEN.FORMAT.finditer(text)]
                                self.assertEqual(formats(value), formats(reference[key]), key)

    def test_repository_owned_catalogs_merge_and_reject_cross_repository_duplicates(self):
        for name, repository in (("xphoton", "user/xphoton"), ("browser", "user/browser")):
            for language in GEN.LANGUAGES:
                self.assertTrue((ROOT / repository / "translations" / (language + ".json")).is_file())
                self.assertFalse((ROOT / "translations" / language / (name + ".json")).exists())
        sources = GEN.translation_files(ROOT / "translations")
        self.assertIn(ROOT / "user/xphoton/translations/zh_CN.json", sources)
        self.assertIn(ROOT / "user/browser/translations/en_US.json", sources)
        combined = GEN.generate(ROOT / "translations", strict=True)
        self.assertIn('"xphoton.', combined)
        self.assertIn('"browser.', combined)
        with tempfile.TemporaryDirectory(prefix="xj380-owned-catalog-") as directory:
            work = Path(directory)
            self.write_catalogs(work)
            application = work / "application"
            application.mkdir()
            for language in ("zh_CN", "en_US", "zh_MS"):
                (application / (language + ".json")).write_text('{"app.label":"Application"}')
            self.assertIn('"app.label"', GEN.generate(work, application_directories=[application]))
            # A standalone --directory fixture never imports the system apps.
            self.assertNotIn('"xphoton.', GEN.generate(work))
            (application / "zh_CN.json").write_text('{"demo.name":"duplicate"}')
            with self.assertRaisesRegex(ValueError, "duplicate"):
                GEN.generate(work, application_directories=[application])

    def test_readonly_session_language_api_and_c_catalog(self):
        from i18n_test_support import prepare_i18n
        from test_ctrlmenu_refresh import function
        with tempfile.TemporaryDirectory(prefix="xj380-session-language-") as directory:
            work = Path(directory)
            prepare_i18n(work)
            (work / "xi18n.h").write_bytes((ROOT / "user/xapi/include/xi18n.h").read_bytes())
            native = (ROOT / "special/xtui.cpp").read_text()
            runtime = (ROOT / "user/xapi/xlanguage.cpp").read_text()
            program = '''#include <cassert>
#include <cstdint>
#include "language.h"
#include "xi18n.h"
static bool ready;
static int display_session_language;
static bool close_during_read;
static int readiness_reads;
static bool user_session_is_ready() { return ready && !(close_during_read && ++readiness_reads > 1); }
using INT64 = int64_t;
static uint64_t forced_result = (uint64_t)-1;
''' + function(native, "int ui_language_snapshot()") + '\n' + function(native, "static void publish_ui_language(") + '''
static uint64_t enter_syscall(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                              uint64_t d, uint64_t e, uint64_t f)
{
    assert(number == XJ380_GET_UI_LANGUAGE_SYSCALL && !(a | b | c | d | e | f));
    return forced_result == (uint64_t)-1 ? (uint64_t)ui_language_snapshot() : forced_result;
}
''' + function(runtime, 'extern "C" int xapi_GetLanguage(') + '''
int main()
{
    for (int language = 0; language < XJ380_LANGUAGE_COUNT; ++language)
    {
        ready = false;
        publish_ui_language(language);
        assert(xapi_GetLanguage() == 0); // Hidden throughout login/logout.
        ready = true;
        assert(xapi_GetLanguage() == language);
    }
    publish_ui_language(99);
    assert(xapi_GetLanguage() == 0);
    publish_ui_language(6);
    close_during_read = true;
    assert(xapi_GetLanguage() == 0); // The session closes between the two reads.
    close_during_read = false;
    forced_result = (uint64_t)-38; // An older kernel without the extension.
    assert(xapi_GetLanguage() == 0);
    forced_result = 7;
    assert(xapi_GetLanguage() == 0);
}
'''
            (work / "main.cpp").write_text(program)
            subprocess.run(["g++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(work / "main.cpp"), "-o", str(work / "snapshot")], check=True)
            subprocess.run([str(work / "snapshot")], check=True, timeout=20)
            (work / "main.c").write_text('''#include <assert.h>
#include <string.h>
#include "host_native_i18n.h"
int main(void)
{
    assert(!strcmp(xj380_translate(1, "common.cancel", 0), "Cancel"));
    assert(!strcmp(xj380_translate(6, "common.cancel", 0), "Abbrechen"));
    assert(!strcmp(xj380_translate(6, "missing.message", "fallback"), "fallback"));
}
''')
            subprocess.run(["gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(work / "main.c"),
                            "-o", str(work / "c-lookup")], check=True)
            subprocess.run([str(work / "c-lookup")], check=True, timeout=20)

    def write_catalogs(self, path):
        for language in GEN.LANGUAGES:
            data = {"demo.name": "演示", "demo.count": "%s: %d"} if language in ("zh_CN", "zh_MS") else {}
            if language == "en_US":
                data = {"demo.name": "Demo", "demo.count": "%s: %d"}
            if language == "fr":
                data = {"demo.name": "Français"}
            (path / (language + ".json")).write_text(json.dumps(data, ensure_ascii=False))

    def test_language_ids_and_seed_compatibility(self):
        c_header = (ROOT / "OpenXJ380/include/user/language.h").read_text()
        rust = (ROOT / "user/rust_i18n.rs").read_text()
        for index, name in enumerate(("ZH_CN", "EN_US", "ZH_MS", "ZH_TW", "JA_JP", "FR", "DE", "COUNT")):
            self.assertRegex(c_header, rf"#define XJ380_LANGUAGE_{name}\s+{index}\b")
            self.assertRegex(rust, rf"pub const XJ380_LANGUAGE_{name}: c_int = {index};")
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ is required")
        program = r'''
#include <cassert>
#include <cmath>
#include <cstring>
#include "language.h"
int main()
{
    const char *codes[] = {"zh_CN", "en_US", "zh_MS", "zh_TW", "ja_JP", "fr", "de"};
    for (int i = 0; i < XJ380_LANGUAGE_COUNT; ++i)
    {
        assert(xj380_language_normalize(i) == i);
        assert(xj380_language_from_code(codes[i]) == i);
        assert(!strcmp(xj380_language_code(i), codes[i]));
        assert(xj380_language_name(i)[0]);
        double number_value = i;
        assert(xj380_language_from_number(&number_value) == i);
        char number[] = {char('0' + i), '\n', 0};
        assert(xj380_language_from_code(number) == i);
    }
    assert(xj380_language_from_code("en") == 1 && xj380_language_from_code("EN-US\r\n") == 1);
    assert(xj380_language_from_code("zh-MS") == 2 && xj380_language_from_code("ZH_ms\n") == 2);
    assert(xj380_language_from_code("ja-JP") == 4 && xj380_language_from_code("DE\n") == 6);
    assert(!strcmp(xj380_language_name(3), "繁體中文（中國台灣）"));
    assert(xj380_language_from_code("zh") == 0 && xj380_language_from_code(nullptr) == 0);
    assert(xj380_language_from_code("unknown") == 0 && xj380_language_from_code("7") == 0);
    for (double invalid : {-1.0, 1.5, 7.0, double(INFINITY), double(NAN)}) assert(xj380_language_from_number(&invalid) == 0);
    assert(xj380_language_normalize(-1) == 0 && xj380_language_normalize(999) == 0);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-language-") as directory:
            work = Path(directory)
            (work / "language.h").write_text(c_header)
            (work / "main.cpp").write_text(program)
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-include", "initializer_list",
                            str(work / "main.cpp"), "-o", str(work / "main")], check=True)
            subprocess.run([str(work / "main")], check=True, timeout=20,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_incremental_fragments_strict_and_invalid_translations(self):
        with tempfile.TemporaryDirectory(prefix="xj380-catalog-") as directory:
            path = Path(directory)
            self.write_catalogs(path)
            self.assertIn("Français", GEN.generate(path))
            with self.assertRaisesRegex(ValueError, "missing"):
                GEN.generate(path, strict=True)
            for language in ("zh_CN", "en_US"):
                (path / language).mkdir()
                (path / language / "app.json").write_text(json.dumps({"app.open": "Open"}))
            self.assertIn("app.open", GEN.generate(path))
            (path / "fr.json").write_text('{"unknown.key":"x"}')
            with self.assertRaisesRegex(ValueError, "unknown"):
                GEN.generate(path)
            (path / "fr.json").write_text('{"demo.count":"%s: %s"}')
            with self.assertRaisesRegex(ValueError, "printf"):
                GEN.generate(path)
            (path / "fr.json").write_text('{"demo.name":"a","demo.name":"b"}')
            with self.assertRaisesRegex(ValueError, "duplicate"):
                GEN.generate(path)
            (path / "fr.json").write_text('{"demo.name":"\\u0000"}')
            with self.assertRaisesRegex(ValueError, "NUL"):
                GEN.generate(path)
            (path / "fr.json").write_text('{"demo.count":"%2$s: %1$d"}')
            with self.assertRaisesRegex(ValueError, "positional"):
                GEN.generate(path)

    def test_language_reader_without_sse(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-language-gpr-") as directory:
            work = Path(directory)
            (work / "language.h").write_text((ROOT / "OpenXJ380/include/user/language.h").read_text())
            (work / "main.cpp").write_text(r'''
#include <cassert>
#include "language.h"
int main()
{
    static const double valid[] = {0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0};
    for (int i = 0; i < XJ380_LANGUAGE_COUNT; ++i) assert(xj380_language_from_number(&valid[i]) == i);
    static const double invalid[] = {-1.0, 0.5, 7.0, 100000000000.0};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
        assert(xj380_language_from_number(&invalid[i]) == 0);
}
''')
            subprocess.run([compiler, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-mgeneral-regs-only",
                            str(work / "main.cpp"), "-o", str(work / "main")], check=True)
            subprocess.run([str(work / "main")], check=True, timeout=20)

    def test_readonly_lookup_aliases_fallback_and_independent_zh_ms(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-catalog-runtime-") as directory:
            work = Path(directory)
            self.write_catalogs(work)
            (work / "zh_MS.json").write_text(json.dumps({"demo.name": "独立文案"}, ensure_ascii=False))
            (work / "catalog.h").write_text(GEN.generate(work))
            (work / "language.h").write_text((ROOT / "OpenXJ380/include/user/language.h").read_text())
            helper = (ROOT / "include/user/i18n.h").read_text().replace('"../../out/i18n/catalog.h"', '"catalog.h"')
            (work / "i18n.h").write_text(helper)
            program = r'''
#include <cassert>
#include <cstring>
#include "i18n.h"
int main()
{
    assert(!strcmp(xj380_translate(0, "demo.name", nullptr), "演示"));
    assert(!strcmp(xj380_translate(1, "demo.name", nullptr), "Demo"));
    assert(!strcmp(xj380_translate(2, "demo.name", nullptr), "独立文案"));
    assert(!strcmp(xj380_translate(5, "demo.name", nullptr), "Français"));
    assert(!strcmp(xj380_translate(5, "Demo", "fallback"), "Français"));
    assert(!strcmp(xj380_translate(6, "demo.name", nullptr), "演示"));
    assert(!strcmp(xj380_translate(6, "demo.name", "caller fallback"), "caller fallback"));
    assert(!strcmp(xj380_translate(-1, "demo.name", nullptr), "演示"));
    assert(!strcmp(xj380_translate(99, "demo.name", nullptr), "演示"));
    assert(!strcmp(xj380_translate(0, "unknown", nullptr), "unknown"));
    assert(!strcmp(xj380_translate(0, nullptr, nullptr), ""));
    assert(!strcmp(xj380_translate(0, nullptr, "fallback"), "fallback"));
    // Duplicate English source text requires a stable context key.
    assert(!strcmp(xj380_translate(0, "%s: %d", "context"), "context"));
}
'''
            # Add two contexts with the same English source to exercise alias exclusion.
            for language in ("zh_CN", "en_US"):
                (work / language).mkdir()
                (work / language / "context.json").write_text(json.dumps({"other.count": "%s: %d"}))
            (work / "catalog.h").write_text(GEN.generate(work))
            (work / "main.cpp").write_text(program)
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-pie", "-no-pie", str(work / "main.cpp"), "-o", str(work / "main")], check=True)
            subprocess.run([str(work / "main")], check=True, timeout=20,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
