#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check POSIX mkdir and concurrent Java parent creation on the production desktop."""
import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import uuid

import run_jdk_qemu as jdk


def prepare(stage, work, token):
    jdk.prepare(stage, work, "mixed", False, False, False)
    home = stage / "users/runtimeprobe"
    shutil.copy2(jdk.ROOT / "tests/JavaMkdirProbe.java", home / "JavaMkdirProbe.java")
    script = rf"""if [ ! -f /users/runtimeprobe/.jdk-started ]; then
  : > /users/runtimeprobe/.jdk-started
  export PATH=/usr/bin:/bin
  unset JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS CLASSPATH
  java17 -Djava.security.egd=file:/dev/urandom /users/runtimeprobe/JavaMkdirProbe.java /users/runtimeprobe/mkdir-data > /users/runtimeprobe/probe.txt 2>&1
  printf '%s\n' $? > /users/runtimeprobe/probe.status
  printf 'JDK_%s %s\n' DONE {token} > /users/runtimeprobe/done.txt
fi
"""
    (home / ".bashrc").write_text(script)
    (work / "guest-script.sh").write_text(script)
    return {"kernel_sha256": jdk.jdk_runtime.digest(stage / "system/kernel.krl"),
            "probe_sha256": jdk.jdk_runtime.digest(home / "JavaMkdirProbe.java")}


def main():
    jdk.require_unlocked(jdk.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--timeout", type=int, default=1200)
    parser.add_argument("--expect-missing-parent-failure", action="store_true")
    args = parser.parse_args()
    work = args.artifact_dir.resolve()
    work.mkdir(parents=True, exist_ok=True)
    assert not (work / "stage").exists() and not (work / "boot").exists(), "choose fresh artifacts"
    stage, image = work / "stage", work / "mkdir.img"
    token = uuid.uuid4().hex
    result = {"status": "FAIL", "cpus": args.cpus, "token": token}
    try:
        result.update(prepare(stage, work, token))
        spec = importlib.util.spec_from_file_location("mkdir_images", jdk.ROOT / "OpenXJ380/tools/make_disk_image.py")
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem="ext4", size_mib=1090, esp_mib=64)
        try:
            jdk.boot(image, work / "boot", token, args.cpus, args.timeout, False, qemu=args.qemu)
        finally:
            root = work / "root.img"
            jdk.partition(image, root)
            subprocess.run(["debugfs", "-R", "rdump /users/runtimeprobe " + str(work), str(root)],
                           check=True, capture_output=True)
        result["output"] = (work / "runtimeprobe/probe.txt").read_text()
        result["exit"] = (work / "runtimeprobe/probe.status").read_text().strip()
        if args.expect_missing_parent_failure:
            assert result["exit"] == "1" and "mkdir created missing parents" in result["output"]
            result["status"] = "CONTROL_PASS"
        else:
            assert result["exit"] == "0" and result["output"].strip() == "POSIX_MKDIR_PASS concurrent_paths=80"
            result["status"] = "PASS"
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
