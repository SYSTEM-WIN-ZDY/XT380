"""Expose production text ABI declarations to hosted application test adapters."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def prepare_native_text_headers(directory):
    directory = Path(directory)
    (directory / "xtext.h").write_bytes((ROOT / "user/xapi/include/xtext.h").read_bytes())
    gui = (ROOT / "user/xapi/include/xguiapi.h").read_text()
    declarations = gui[gui.index("// Signed client coordinates;"):gui.index("UINT64 xapi_CalcTextWidth")]
    (directory / "native_text_host_api.h").write_text(
        "#pragma once\n#include <cstdint>\n#include <cstring>\n#include <xtext.h>\n"
        "using INT32 = int32_t;\nusing WSTR = char *;\n" + declarations)
