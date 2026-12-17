#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build, test and package a cold Maven project in XJ380; run its JIT HTTP JAR three times."""
import argparse
import concurrent.futures
import http.client
import importlib.util
import json
from pathlib import Path
import shlex
import socket
import subprocess
import time
from urllib.parse import urlsplit
import uuid
import xml.etree.ElementTree as ET
import zipfile

import run_jdk_qemu as jdk
from tools import maven_runtime

TESTS = {"emptyLedger", "unicodeSurvivesReload", "replacementPreservesAllEntries",
         "invalidNameLeavesStorageUnchanged", "invalidAmountLeavesStorageUnchanged",
         "overflowIsRejectedBeforeWrite", "snapshotsCannotMutateTheLedger",
         "concurrentWritersHaveUniqueIds", "testsRunInSeparateJitJvm"}


def settings(proxy):
    root = ET.Element("settings", xmlns="http://maven.apache.org/SETTINGS/1.2.0")
    if proxy:
        parsed = urlsplit(proxy)
        if (parsed.scheme != "http" or not parsed.hostname or not parsed.port or parsed.username
                or parsed.password or parsed.path not in ("", "/") or parsed.query or parsed.fragment):
            raise ValueError("proxy must be an explicit HTTP CONNECT host and port without credentials")
        proxies = ET.SubElement(root, "proxies")
        for protocol in ("http", "https"):
            entry = ET.SubElement(proxies, "proxy")
            for name, value in (("id", "acceptance-" + protocol), ("active", "true"),
                                ("protocol", protocol), ("host", parsed.hostname), ("port", str(parsed.port)),
                                ("nonProxyHosts", "localhost|127.0.0.1|10.0.2.2")):
                ET.SubElement(entry, name).text = value
    return ET.tostring(root, encoding="unicode") + "\n"


def request(port, token, path, method="GET", value=None, expected=200):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=45)
    try:
        body = json.dumps(value, ensure_ascii=False).encode() if value is not None else None
        connection.request(method, path, body, {"X-Probe": token, "Content-Type": "application/json; charset=utf-8"})
        reply = connection.getresponse()
        result = json.loads(reply.read())
        assert reply.status == expected, (reply.status, result)
        return result
    finally:
        connection.close()


def prepare(stage, work, token, proxy):
    jdk.prepare(stage, work, "mixed", False, False, False)
    lock = maven_runtime.load_lock()
    maven_runtime.stage(stage, maven_runtime.cache_path(), lock)
    maven_runtime.validate(stage, lock)
    home = stage / "users/runtimeprobe"
    assert not (home / "maven-out").exists() and not (home / ".m2").exists()
    assert not (stage / "apps/java/ledger-service/target").exists()
    (home / "maven-settings.xml").write_text(settings(proxy))
    (home / "SecureRandomProbe.java").write_bytes((jdk.ROOT / "tests/SecureRandomProbe.java").read_bytes())
    (home / "JavaMkdirProbe.java").write_bytes((jdk.ROOT / "tests/JavaMkdirProbe.java").read_bytes())
    (home / "JavaClockProbe.java").write_bytes((jdk.ROOT / "tests/JavaClockProbe.java").read_bytes())
    command = ["/usr/bin/jdk17-maven-regression", "/users/runtimeprobe/maven-out", token,
               "/users/runtimeprobe/maven-settings.xml"]
    script = rf"""if [ ! -f /users/runtimeprobe/.jdk-started ]; then
  : > /users/runtimeprobe/.jdk-started
  export PATH=/usr/bin:/bin
  unset JAVA_TOOL_OPTIONS JDK_JAVA_OPTIONS CLASSPATH MAVEN_OPTS MAVEN_ARGS
  java17 -Djava.security.egd=file:/dev/urandom /users/runtimeprobe/JavaClockProbe.java > /users/runtimeprobe/clock.txt 2>&1
  clock_status=$?
  printf '%s\n' "$clock_status" > /users/runtimeprobe/clock.status
  java17 -Djava.security.egd=file:/dev/urandom /users/runtimeprobe/SecureRandomProbe.java > /users/runtimeprobe/entropy.txt 2>&1
  entropy_status=$?
  printf '%s\n' "$entropy_status" > /users/runtimeprobe/entropy.status
  if [ "$clock_status" -ne 0 ]; then
    printf '%s\n' "$clock_status" > /users/runtimeprobe/maven.status
  elif [ "$entropy_status" -eq 0 ]; then
    java17 -Djava.security.egd=file:/dev/urandom /users/runtimeprobe/JavaMkdirProbe.java /users/runtimeprobe/mkdir-data > /users/runtimeprobe/mkdir.txt 2>&1
    mkdir_status=$?
    printf '%s\n' "$mkdir_status" > /users/runtimeprobe/mkdir.status
    if [ "$mkdir_status" -eq 0 ]; then
      {shlex.join(command)} > /users/runtimeprobe/maven.txt 2>&1
      printf '%s\n' $? > /users/runtimeprobe/maven.status
    else
      printf '%s\n' "$mkdir_status" > /users/runtimeprobe/maven.status
    fi
  else
    printf '%s\n' "$entropy_status" > /users/runtimeprobe/maven.status
  fi
  printf 'JDK_%s %s\n' DONE {token} > /users/runtimeprobe/done.txt
fi
"""
    (home / ".bashrc").write_text(script)
    (work / "guest-script.sh").write_text(script)
    project = stage / "apps/java/ledger-service"
    return {"kernel_sha256": jdk.jdk_runtime.digest(stage / "system/kernel.krl"),
            "jdk_archive_sha256": jdk.jdk_runtime.load_lock()["sha256"], "maven_archive_sha256": lock["sha256"],
            "empty_repository_before_boot": True, "no_project_classes_before_boot": True,
            "sources_sha256": {p.relative_to(project).as_posix(): jdk.jdk_runtime.digest(p)
                               for p in sorted(project.rglob("*")) if p.is_file()}}


def inspect_tests(directory):
    reports = list(directory.glob("TEST-*.xml"))
    assert len(reports) == 1, "missing or unexpected test report"
    suite = ET.parse(reports[0]).getroot()
    assert suite.get("tests") == "9" and all(suite.get(key) == "0" for key in ("failures", "errors", "skipped"))
    tests = suite.findall("testcase")
    assert len(tests) == 9 and {test.get("name") for test in tests} == TESTS
    assert all(test.get("classname") == "xj380.ledger.LedgerTest" and not list(test) for test in tests)
    assert all(float(element.get("time", "-1")) >= 0 for element in [suite, *tests]), "negative/missing JUnit time"
    return sorted(TESTS)


def check_build_output(text):
    assert "BUILD SUCCESS" in text and "Tests run: 9, Failures: 0, Errors: 0, Skipped: 0" in text
    assert "[ERROR]" not in text and "BYE_ACK" not in text, "Surefire/Maven reported an abnormal build"


def inspect(evidence, token):
    home = evidence / "runtimeprobe"
    work = home / "maven-out"
    assert (home / "clock.status").read_text().strip() == "0", "Java wall clock moved backwards"
    assert (home / "clock.txt").read_text().strip() == "JAVA_CLOCK_PASS threads=4"
    assert (home / "entropy.status").read_text().strip() == "0", "JDK OS random provider failed"
    assert (home / "entropy.txt").read_text().strip() == "NATIVE_PRNG_PASS"
    assert (home / "mkdir.status").read_text().strip() == "0", "Java concurrent mkdir preflight failed"
    assert (home / "mkdir.txt").read_text().strip() == "POSIX_MKDIR_PASS concurrent_paths=80"
    assert (home / "maven.status").read_text().strip() == "0"
    for step in ("version", "online", "offline", "dependencies", "lifecycle"):
        assert (work / (step + ".status")).read_text().strip() == "0", "Maven guest step failed: " + step
    identity = (work / "version.txt").read_text()
    assert "Apache Maven 3.10.1" in identity and "Java version: 17.0.21" in identity
    for step in ("online", "offline"):
        text = (work / (step + ".txt")).read_text()
        check_build_output(text)
    assert not list((work / "online-test-reports").glob("*.dump*")), "online fork produced a crash/exit dump"
    assert not list((work / "project/target/surefire-reports").glob("*.dump*")), "offline fork produced a crash/exit dump"
    online_tests = inspect_tests(work / "online-test-reports")
    offline_tests = inspect_tests(work / "project/target/surefire-reports")
    jar = work / "project/target/ledger-service-1.0.0.jar"
    assert jar.read_bytes() == (work / "first-build.jar").read_bytes(), "online and offline JARs differ"
    with zipfile.ZipFile(jar) as archive:
        assert archive.testzip() is None
        manifest = archive.read("META-INF/MANIFEST.MF").decode().replace("\r\n", "\n").replace("\n ", "")
        assert "Main-Class: xj380.ledger.LedgerServer\n" in manifest
        assert "lib/gson-2.15.0.jar" in manifest and "lib/error_prone_annotations-2.50.0.jar" in manifest
        classes = [name for name in archive.namelist() if name.endswith(".class")]
        assert set(classes) == {"xj380/ledger/" + name + ".class" for name in
                                ("Entry", "Ledger", "LedgerServer", "ServiceLifecycle")}
        for name in classes:
            data = archive.read(name)
            assert data[:4] == b"\xca\xfe\xba\xbe" and int.from_bytes(data[6:8], "big") == 61
            assert data == (work / "project/target/classes" / name).read_bytes()
    jars = sorted((work / "repository").rglob("*.jar"))
    assert len(jars) > 30, "no cold Maven dependency downloads"
    vendor = evidence / "stage/usr/share/maven/apache-maven-3.10.1/lib"
    dependencies = {}
    for name in ("gson-2.15.0.jar", "error_prone_annotations-2.50.0.jar"):
        dependency = work / "project/target/lib" / name
        assert dependency.read_bytes() == (vendor / name).read_bytes(), "runtime dependency differs from pinned archive"
        copies = list((work / "repository").rglob(name))
        assert len(copies) == 1 and copies[0].read_bytes() == dependency.read_bytes()
        assert "central" in copies[0].with_name("_remote.repositories").read_text()
        dependencies[name] = jdk.jdk_runtime.digest(dependency)
    assert len(list((work / "project/target/lib").glob("*.jar"))) == 2, "test dependencies included in product"
    cycles = []
    for cycle in range(1, 4):
        output = work / ("cycle-" + str(cycle))
        nonce = token + "-c" + str(cycle)
        assert (output / "status").read_text() == "0\n" and (output / "server.stderr").read_text() == ""
        assert (output / "server.txt").read_text().splitlines() == [
            "MAVEN_SERVICE_READY " + nonce, "MAVEN_SERVICE_PASS " + nonce]
        assert json.loads((output / "server-result.json").read_text()) == {
            "token": nonce, "requests": 29, "entries": cycle * 24, "total": cycle * 300}
        resources = dict(line.split("=", 1) for line in (output / "resources.txt").read_text().splitlines())
        assert int(resources["fd-after"]) <= int(resources["fd-before"])
        assert int(resources["threads-after"]) <= int(resources["threads-before"]) + 1
        code = [element for element in ET.parse(output / "jit.xml").getroot().iter("nmethod")
                if element.get("compiler") in ("c1", "c2") and int(element.get("entry", "0"), 16)
                and int(element.get("size", "0"))]
        assert code, "server JVM installed no JIT machine code"
        cycles.append({"cycle": cycle, "resources": resources, "jit_compilers": sorted({e.get("compiler") for e in code}),
                       "installed_jit_methods": len(code)})
    entries = json.loads((work / "storage/entries.json").read_text())
    assert len(entries) == 72 and {entry["id"] for entry in entries} == set(range(1, 73))
    assert sum(entry["amount"] for entry in entries) == 900
    assert (work / "lifecycle.txt").read_text().splitlines() == [
        *("MAVEN_CYCLE_PASS " + token + "-c" + str(i) for i in range(1, 4)),
        "MAVEN_LIFECYCLE_PASS " + token + " cycles=3"]
    return {"online_tests": online_tests, "offline_tests": offline_tests, "reproducible_jar_sha256":
            jdk.jdk_runtime.digest(jar), "runtime_dependencies": dependencies, "downloaded_jars": len(jars),
            "cycles": cycles, "persisted_entries": 72, "persisted_total": 900}


def main():
    jdk.require_unlocked(jdk.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--timeout", type=int, default=3600)
    parser.add_argument("--qemu", default="qemu-system-x86_64")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--tcg-thread", choices=("multi", "single"), default="multi")
    parser.add_argument("--proxy-url")
    parser.add_argument("--gui-regression", action="store_true")
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    assert not (evidence / "stage").exists() and not (evidence / "boot").exists(), "choose fresh artifacts"
    token = uuid.uuid4().hex
    stage, image = evidence / "stage", evidence / "maven.img"
    result = {"status": "FAIL", "cpus": args.cpus, "token": token, "proxy_url": args.proxy_url,
              "default_jit": True, "tls_verification": True, "accel": args.accel, "tcg_thread": args.tcg_thread if args.accel == "tcg" else None, "gui_regression": args.gui_regression,
              "qemu_version": subprocess.check_output([args.qemu, "--version"], text=True).splitlines()[0]}
    replies = []
    try:
        result.update(prepare(stage, evidence, token, args.proxy_url))
        spec = importlib.util.spec_from_file_location("maven_images", jdk.ROOT / "OpenXJ380/tools/make_disk_image.py")
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem="ext4", size_mib=1536, esp_mib=64)
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]

        def probe(vm, disk):
            for cycle in range(1, 4):
                nonce = token + "-c" + str(cycle)
                marker = ("MAVEN_SERVICE_READY " + nonce + "\n").encode()
                marker_file = "/users/runtimeprobe/maven-out/cycle-" + str(cycle) + "/server.txt"
                done = ("JDK_DONE " + token + "\n").encode()
                next_scan = 0.0
                def ready():
                    nonlocal next_scan
                    vm.healthy()
                    assert "WSOD HALTED" not in vm.serial(), "Maven guest kernel WSOD"
                    if time.monotonic() < next_scan:
                        return False
                    next_scan = time.monotonic() + 3
                    return (disk.contains(marker_file, marker) or
                            disk.contains("/users/runtimeprobe/done.txt", done))
                vm.wait(ready, args.timeout, "maven-build-and-cycle-" + str(cycle))
                assert disk.contains(marker_file, marker), "guest failed before Maven service cycle " + str(cycle)
                health = request(port, nonce, "/health")
                assert (health["token"] == nonce and "mixed" in health["vm"] and health["version"] == "17.0.21"
                        and health["gson"] == "com.google.gson.Gson")
                before = request(port, nonce, "/entries")
                assert before["token"] == nonce and len(before["entries"]) == (cycle - 1) * 24
                assert before["total"] == (cycle - 1) * 300
                def post(index):
                    value = {"name": nonce + ":中文记录🌌:" + str(index), "amount": index + 1}
                    answer = request(port, nonce, "/entries", "POST", value, 201)
                    assert answer["name"] == value["name"] and answer["amount"] == value["amount"]
                    return answer
                with concurrent.futures.ThreadPoolExecutor(max_workers=4) as workers:
                    entries = list(workers.map(post, range(24)))
                assert {entry["id"] for entry in entries} == set(range((cycle - 1) * 24 + 1, cycle * 24 + 1))
                request(port, nonce, "/entries", "POST", {"name": "invalid", "amount": 0}, 400)
                after = request(port, nonce, "/entries")
                assert len(after["entries"]) == cycle * 24 and after["total"] == cycle * 300
                if args.gui_regression and cycle == 2:
                    shells = vm.serial().count("shell: input ready")
                    vm.click(363, 10)
                    vm.wait(lambda: "Process Name: shell" in vm.serial() and
                            vm.serial().count("shell: input ready") > shells, 60, "native-terminal-with-maven-service")
                    vm.line("/apps/busyterm/busyterm.elf")
                    vm.wait_shell("busyterm: bash ready", 2, False)
                    vm.screenshot("second-terminal-with-maven-service")
                    vm.click(335, 10)
                    vm.wait(lambda: "Process Name: ctrlmenu" in vm.serial(), 40, "control-center-with-maven-service")
                    time.sleep(2)
                    vm.click(110, 456)
                    vm.screenshot("control-center-with-maven-service")
                stopped = request(port, nonce, "/shutdown", "POST", {})
                assert stopped == {"token": nonce, "stopped": True}
                replies.append({"cycle": cycle, "token": nonce, "health": health, "created": entries,
                                "persisted_entries": len(after["entries"]), "persisted_total": after["total"]})
                (evidence / "http-responses.json").write_text(json.dumps(replies, ensure_ascii=False, indent=2) + "\n")

        network = ["-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0", "-netdev",
                   f"user,id=net0,hostfwd=tcp:127.0.0.1:{port}-:18080", "-device", "e1000,netdev=net0"]
        try:
            jdk.boot(image, evidence / "boot", token, args.cpus, args.timeout, False,
                     qemu=args.qemu, network_args=network, service_probe=probe, accel=args.accel, tcg_thread=args.tcg_thread)
        finally:
            root = evidence / "root.img"
            jdk.partition(image, root)
            subprocess.run(["debugfs", "-R", "rdump /users/runtimeprobe " + str(evidence), str(root)],
                           check=True, capture_output=True)
        result["project"] = inspect(evidence, token)
        result["http_cycles"] = len(replies)
        result["status"] = "PASS"
    except Exception as failure:
        result["error"] = str(failure)
        raise
    finally:
        (evidence / "result.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")
        print(json.dumps(result, ensure_ascii=False, indent=2), flush=True)


if __name__ == "__main__":
    main()
