#!/usr/bin/env python3
"""Honor the project's manual pause marker before starting build operations."""
from __future__ import annotations

import os
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def require_unlocked(root: Path) -> None:
    marker = root / ".dontclean"
    try:
        # lstat also catches a dangling symlink; any entry means "in use".
        marker.lstat()
    except FileNotFoundError:
        return
    except OSError as error:
        print(f"无法检查项目使用标记 {marker}，已拒绝执行：{error}", file=sys.stderr)
        raise SystemExit(1) from error
    print(f"项目正在使用：检测到 {marker}。已拒绝构建、清理及其他 Ninja 操作。\n"
          "请与使用者确认结束后，手动移除 .dontclean 再重试。", file=sys.stderr)
    raise SystemExit(1)


def find_ninja(root: Path) -> str:
    wrapper = (root / "ninja").resolve()
    for directory in os.get_exec_path():
        candidate = Path(directory or ".") / "ninja"
        if candidate.is_file() and os.access(candidate, os.X_OK) and candidate.resolve() != wrapper:
            return str(candidate.resolve())
    print("找不到系统 Ninja，请先安装 ninja-build 并检查 PATH。", file=sys.stderr)
    raise SystemExit(127)


def ninja_arguments(arguments: list[str]) -> list[str]:
    """Treat 'installed.iso wine' as a single packaging request, never two jobs."""
    installers = {"installed.iso", "installer.iso"}
    if "wine" not in arguments or not installers.intersection(arguments):
        return arguments
    # Only rewrite build goals. Ninja tools and option values (such as a
    # manifest named wine) must reach the original parser unchanged.
    goals = {}
    options, value = True, False
    for index, arg in enumerate(arguments):
        if value:
            value = False
        elif options and arg == "--":
            options = False
        elif options and arg.startswith("-"):
            if not arg.startswith("--"):
                for position, option in enumerate(arg[1:], 2):
                    if option == "t":
                        return arguments
                    if option in "Cdfjklw":
                        value = position == len(arg)
                        break
        elif arg == "wine" or arg in installers:
            goals[index] = arg
    if "wine" not in goals.values() or not installers.intersection(goals.values()):
        return arguments
    first = min(goals)
    return ["wine-installer-iso" if i == first else arg
            for i, arg in enumerate(arguments) if i == first or i not in goals]


def main() -> None:
    require_unlocked(ROOT)
    executable = find_ninja(ROOT)
    # Keep Ninja's argument parsing, working-directory and exit/signal behavior.
    try:
        os.execv(executable, [executable, *ninja_arguments(sys.argv[1:])])
    except OSError as error:
        print(f"无法启动 Ninja：{error}", file=sys.stderr)
        raise SystemExit(127) from error


if __name__ == "__main__":
    main()
