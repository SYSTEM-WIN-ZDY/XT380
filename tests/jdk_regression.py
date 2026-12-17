"""Read back the guest regression results and reject prebuilt or unrelated evidence."""
import hashlib
import subprocess
import xml.etree.ElementTree as ET
import zipfile

CASES = ("packages", "dependency_jar", "threads", "exceptions", "files", "reflection")
STEPS = ("compile-dependency", "jar-dependency", "compile-application", "jar-application", "run")
APP_CLASSES = ("Checks", "RegressionMain", "ThreadChecks", "ExceptionChecks", "FileChecks", "ReflectTarget")


def build_signal_probe(source, destination):
    subprocess.run(["clang", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none",
                    str(source), "-o", str(destination)], check=True)
    binary = bytearray(destination.read_bytes())
    binary[7] = 3  # GNU/Linux OSABI identifies this freestanding static Linux ELF.
    destination.write_bytes(binary)
    destination.chmod(0o755)


def check_output(output):
    lines = output.splitlines()
    for name in CASES:
        assert lines.count("CASE_START " + name) == 1, "missing or repeated case start: " + name
        assert lines.count("CASE_PASS " + name) == 1, "missing or repeated case pass: " + name
    assert not any(line.startswith("CASE_FAIL ") for line in lines), "regression case failed"
    assert lines[-1:] == ["JAVA_REGRESSION_PASS cases=6"], "missing regression completion"
    return list(CASES)


def check_steps(output):
    lines = output.splitlines()
    previous = -1
    for name in STEPS:
        start, passed = "STEP_START " + name, "STEP_PASS " + name
        assert lines.count(start) == lines.count(passed) == 1, "missing or repeated step: " + name
        first, last = lines.index(start), lines.index(passed)
        assert previous < first < last, "incorrect step order: " + name
        previous = last
    assert not any(line.startswith("STEP_FAIL ") for line in lines), "regression step failed"
    assert lines[-1:] == ["STEP_PASS run"], "missing final step completion"
    return check_output("\n".join(lines[lines.index("STEP_START run") + 1:-1]))


def manifest_attributes(data):
    text = data.decode("utf-8").replace("\r\n", "\n")
    section = text.split("\n\n", 1)[0].replace("\n ", "")
    return {name.lower(): value.strip() for name, value in
            (line.split(":", 1) for line in section.splitlines() if ":" in line)}


def inspect_jar(path, classes):
    digests = {}
    with zipfile.ZipFile(path) as archive:
        names = archive.namelist()
        assert len(names) == len(set(names)), "duplicate JAR entries"
        assert archive.testzip() is None, "corrupt guest JAR"
        for generated in sorted(classes.rglob("*.class")):
            relative = generated.relative_to(classes).as_posix()
            bytecode = generated.read_bytes()
            assert len(bytecode) >= 10 and bytecode[:8] == b"\xca\xfe\xba\xbe\x00\x00\x00\x3d", relative
            assert archive.read(relative) == bytecode, "JAR differs from guest class: " + relative
            digests[relative] = hashlib.sha256(bytecode).hexdigest()
        assert digests, "guest compilation produced no classes"
        assert set(digests) == {name for name in names if name.endswith(".class")}, "uncompiled JAR class"
        attributes = manifest_attributes(archive.read("META-INF/MANIFEST.MF"))
    return {"sha256": hashlib.sha256(path.read_bytes()).hexdigest(), "classes": digests,
            "manifest": attributes}


def inspect_outputs(directory):
    for name in STEPS:
        assert (directory / (name + ".status")).read_text().strip() == "0", "failed regression step: " + name
    cases = check_output((directory / "run.txt").read_text())
    dependency = inspect_jar(directory / "dependency.jar", directory / "dependency-classes")
    application = inspect_jar(directory / "regression.jar", directory / "app-classes")
    assert "xj380/regression/lib/Calculator.class" in dependency["classes"], "missing dependency class"
    for name in APP_CLASSES:
        assert "xj380/regression/" + name + ".class" in application["classes"], "missing application class"
    assert not any(name.startswith("xj380/regression/lib/") for name in application["classes"]), "flattened dependency"
    assert application["manifest"].get("main-class") == "xj380.regression.RegressionMain", "wrong application entry"
    assert application["manifest"].get("class-path") == "dependency.jar", "wrong dependency classpath"
    with zipfile.ZipFile(directory / "dependency.jar") as archive:
        assert archive.read("dependency.txt") == b"XJ380 dependency resource\n", "wrong dependency resource"
    text = directory / "data/数据/读写.txt"
    assert text.read_text() == "XJ380 Java 文件读写\nappend\n", "guest text readback"
    binary = directory / "data/数据/channel.bin"
    expected = bytearray((index * 17 + 3) & 255 for index in range(8_000))
    expected[4_095:4_352] = b"Z" * 257
    assert binary.read_bytes() == expected, "guest channel write readback"
    return {"cases": cases, "dependency": dependency, "application": application,
            "file_sha256": hashlib.sha256(binary.read_bytes()).hexdigest()}


def compiled_methods(log):
    methods = []
    for record in ET.fromstring(log).iter("nmethod"):
        method = record.get("method", "")
        if not method.startswith("xj380.regression.") or record.get("compiler") not in ("c1", "c2"):
            continue
        if not int(record.get("entry", "0"), 16) or not int(record.get("size", "0")):
            continue
        methods.append({name: record.get(name) for name in
                        ("compile_id", "compiler", "level", "entry", "size", "method")})
    main = "xj380.regression.RegressionMain main ([Ljava/lang/String;)V"
    assert {record["compiler"] for record in methods if record["method"] == main} == {"c1", "c2"}, \
        "regression main has no C1/C2 machine code"
    return methods
