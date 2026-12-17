#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check Java clocks, ProcessBuilder pipes and small file writes inside XJ380."""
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
    source = jdk.ROOT / "tests/JavaPipeProbe.java"
    shutil.copy2(source, home / source.name)
    shutil.copy2(jdk.ROOT / "tests/JavaClockProbe.java", home / "JavaClockProbe.java")
    shutil.copy2(jdk.ROOT / "tests/JavaExitProbe.java", home / "JavaExitProbe.java")
    script = rf"""if [ ! -f /users/runtimeprobe/.jdk-started ]; then
  : > /users/runtimeprobe/.jdk-started
  export PATH=/usr/bin:/bin
  unset JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS CLASSPATH
  java17 -Djava.security.egd=file:/dev/urandom /users/runtimeprobe/JavaClockProbe.java > /users/runtimeprobe/clock.txt 2>&1
  printf '%s\n' $? > /users/runtimeprobe/clock.status
  mkdir /users/runtimeprobe/pipe-classes
  javac17 -d /users/runtimeprobe/pipe-classes /users/runtimeprobe/JavaPipeProbe.java /users/runtimeprobe/JavaExitProbe.java > /users/runtimeprobe/javac.txt 2>&1
  compile_status=$?
  printf '%s\n' "$compile_status" > /users/runtimeprobe/javac.status
  if [ "$compile_status" -eq 0 ]; then
    java17 -Djava.security.egd=file:/dev/urandom -cp /users/runtimeprobe/pipe-classes JavaExitProbe /users/runtimeprobe/exit-data > /users/runtimeprobe/exit.txt 2>&1
    printf '%s\n' $? > /users/runtimeprobe/exit.status
    java17 -Djava.security.egd=file:/dev/urandom -cp /users/runtimeprobe/pipe-classes JavaPipeProbe /users/runtimeprobe/pipe-data > /users/runtimeprobe/probe.txt 2>&1
    printf '%s\n' $? > /users/runtimeprobe/probe.status
  fi
  printf 'JDK_%s %s\n' DONE {token} > /users/runtimeprobe/done.txt
fi
"""
    (home / ".bashrc").write_text(script)
    (work / "guest-script.sh").write_text(script)
    return {"kernel_sha256": jdk.jdk_runtime.digest(stage / "system/kernel.krl"),
            "source_sha256": jdk.jdk_runtime.digest(source),
            "clock_source_sha256": jdk.jdk_runtime.digest(home / "JavaClockProbe.java"),
            "exit_source_sha256": jdk.jdk_runtime.digest(home / "JavaExitProbe.java")}


def main():
    jdk.require_unlocked(jdk.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--tcg-thread", choices=("multi", "single"), default="single")
    parser.add_argument("--timeout", type=int, default=900)
    args = parser.parse_args()
    work = args.artifact_dir.resolve()
    work.mkdir(parents=True, exist_ok=True)
    assert not (work / "stage").exists() and not (work / "boot").exists(), "choose fresh artifacts"
    stage, image = work / "stage", work / "pipe.img"
    token = uuid.uuid4().hex
    result = {"status": "FAIL", "cpus": args.cpus, "accel": args.accel, "token": token, "default_jit": True}
    try:
        result.update(prepare(stage, work, token))
        spec = importlib.util.spec_from_file_location("pipe_images", jdk.ROOT / "OpenXJ380/tools/make_disk_image.py")
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem="ext4", size_mib=1090, esp_mib=64)
        try:
            jdk.boot(image, work / "boot", token, args.cpus, args.timeout, False, qemu=args.qemu,
                     accel=args.accel, tcg_thread=args.tcg_thread)
        finally:
            root = work / "root.img"
            jdk.partition(image, root)
            subprocess.run(["debugfs", "-R", "rdump /users/runtimeprobe " + str(work), str(root)],
                           check=True, capture_output=True)
        home = work / "runtimeprobe"
        result["clock_output"] = (home / "clock.txt").read_text()
        result["clock_exit"] = (home / "clock.status").read_text().strip()
        assert (home / "javac.status").read_text().strip() == "0", (home / "javac.txt").read_text()
        result["exit_output"] = (home / "exit.txt").read_text()
        assert (home / "exit.status").read_text().strip() == "0", result["exit_output"]
        assert result["exit_output"].count("EXIT_PASS round=") == 4
        assert result["exit_output"].splitlines()[-1] == "JAVA_EXIT_PASS"
        result["output"] = (home / "probe.txt").read_text()
        assert (home / "probe.status").read_text().strip() == "0", result["output"]
        assert result["output"].splitlines()[-1] == "JAVA_PIPE_PASS"
        assert result["output"].count("PIPE_PASS round=") == 3
        assert result["clock_exit"] == "0", result["clock_output"]
        assert result["clock_output"].strip() == "JAVA_CLOCK_PASS threads=4"
        result["status"] = "PASS"
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
