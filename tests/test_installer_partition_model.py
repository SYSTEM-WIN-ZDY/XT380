# SPDX-License-Identifier: Apache-2.0
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class PartitionModelTests(unittest.TestCase):
    def test_same_disk_preference_explicit_cross_disk_and_requests(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ required")
        with tempfile.TemporaryDirectory(prefix="xj380-partition-ui-") as temporary:
            work = Path(temporary)
            (work / "installer").mkdir()
            shutil.copyfile(ROOT / "user/xapi/include/installer_native.h", work / "installer_native.h")
            shutil.copyfile(ROOT / "include/installer/native_protocol.h", work / "installer/native_protocol.h")
            source = work / "model.cpp"
            source.write_text(r'''
#include "''' + str(ROOT / "user/installer/partition_model.h") + r'''"
#include <cassert>
#include <cstring>
static xj_inst_partition_request submitted;
extern "C" xj_inst_native_i64 xapi_InstallerNativeReleaseTargets(const xj_inst_native_targets *) { return 0; }
extern "C" xj_inst_native_i64 xapi_InstallerPartitionLayout(const xj_inst_partition_request *r, xj_inst_partition_layout *out)
{
    xj_inst_native_initialize(out, sizeof(*out));
    out->session_epoch = r->session_epoch; out->fingerprint = 2000 + r->target_handle;
    out->scheme = r->target_handle == 102 ? 2 : 3;
    out->count = r->target_handle == 102 ? 1 : 2;
    out->rows[0] = {2048, 204800, 1, 1, r->target_handle == 102 ? 4U : 1U, 0};
    out->rows[1] = {206848, 2097152, 3, 4, 0, 0};
    return 0;
}
extern "C" xj_inst_native_i64 xapi_InstallerPartitionInstall(const xj_inst_partition_request *r, xj_inst_native_handle *out)
{
    submitted = *r;
    xj_inst_native_initialize(out, sizeof(*out)); out->session_epoch = r->session_epoch; out->handle = 909;
    return 0;
}
extern "C" xj_inst_native_i64 xapi_InstallerPartitionApply(const xj_inst_partition_request *r, xj_inst_native_handle *out)
{ return xapi_InstallerPartitionInstall(r, out); }
int main()
{
    static installer_ui::NativeModel native;
    static installer_ui::PartitionModel model;
    native.initialize(); native.have_info = true;
    native.info.flags = XJ_INST_NATIVE_INFO_SESSION | XJ_INST_NATIVE_INFO_READY | XJ_INST_NATIVE_INFO_EXT4 |
                        XJ_INST_NATIVE_INFO_PARTITIONS;
    native.info.session_epoch = native.targets.session_epoch = 7; native.info.package_bytes = 500;
    native.info.filesystem = 2; native.info.language = XJ_INST_NATIVE_LANGUAGE_PACKAGE;
    native.info.components = XJ_INST_NATIVE_COMPONENTS_FULL;
    native.targets.count = 3;
    for (unsigned i = 0; i < 3; ++i) native.targets.targets[i].handle = 100 + i;
    assert(!model.refresh(native) && model.count == 5 && model.enabled);
    assert(model.choose(1) && model.esp == 0 && !model.cross_disk && model.writable());
    model.next_esp();
    assert(model.esp == 2 && model.cross_disk);
    xj_inst_partition_request request;
    model.request(native, request);
    assert(request.target_handle == 100 && request.partition == 3 && request.fingerprint == 2100);
    assert(request.esp_handle == 101 && request.esp_partition == 1 && request.esp_fingerprint == 2101);
    assert(request.filesystem == 2 && !request.action);
    model.next_esp(); assert(model.esp == -1 && !model.cross_disk);
    assert(model.choose(4) && !model.writable()); // MBR is visible, never editable.
    assert(model.choose(3) && model.esp == 2 && !model.cross_disk);
    model.next_esp(); assert(model.esp == -1);
    model.next_esp(); assert(model.esp == 0 && model.cross_disk);
    model.request(native, request);
    assert(!model.submit(native, request));
    assert(native.has_job() && !native.targets.count && submitted.target_handle == 101 && submitted.esp_handle == 100);
}
''')
            binary = work / "model"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-I", str(work), str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, env=dict(os.environ,
                ASAN_OPTIONS="detect_leaks=1:abort_on_error=1", UBSAN_OPTIONS="halt_on_error=1"))


if __name__ == "__main__":
    unittest.main()
