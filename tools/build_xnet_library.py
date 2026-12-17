#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build the optional SDK archive with the existing reviewed TLS/runtime inputs."""
import argparse
from pathlib import Path
import os
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--builtins-file", type=Path, required=True)
    parser.add_argument("objects", type=Path, nargs="+")
    args = parser.parse_args()
    output = args.output.resolve()
    builtins = Path(args.builtins_file.read_text().strip()).resolve(strict=True)
    objects = [path.resolve(strict=True) for path in args.objects]
    output.parent.mkdir(parents=True, exist_ok=True)
    # MRI receives only generated simple relative names. Workspace/toolchain
    # paths (including spaces) are passed as symlink targets, never shell code.
    with tempfile.TemporaryDirectory(prefix=".xnet-archive-", dir=output.parent) as directory:
        work = Path(directory)
        (work / "builtins.a").symlink_to(builtins)
        script = ["create library.a", "addlib builtins.a"]
        for index, source in enumerate(objects):
            name = f"m{index:04d}.o"
            (work / name).symlink_to(source)
            script.append("addmod " + name)
        script += ["save", "end"]
        subprocess.run(["ar", "-M"], cwd=work, input="\n".join(script) + "\n", text=True, check=True)
        os.replace(work / "library.a", output)


if __name__ == "__main__":
    main()
