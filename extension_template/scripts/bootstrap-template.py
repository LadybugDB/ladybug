#!/usr/bin/env python3
"""Rename the placeholder "hello" extension to your extension's name.

Usage (from the root of your copied template repo):

    python3 scripts/bootstrap-template.py myextension

This rewrites file contents and renames files containing "hello"/"Hello"/
"HELLO" (e.g. libhello.lbug_extension -> libmyextension.lbug_extension,
HelloExtension -> MyextensionExtension -- snake_case names are converted
to PascalCase, so `my_extension` gives `MyExtensionExtension` -- and the
example HELLO(...) query in the test). Afterwards, replace the example
function's behaviour in hello_function.cpp (renamed to match) with your
own. Delete this script
once you are done bootstrapping.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SKIP_DIRS = {"build", ".git", "ladybug"}
TEXT_SUFFIXES = {".cpp", ".h", ".hpp", ".txt", ".md", ".yml", ".yaml", ".py", ".cmake"}


def camel(name: str) -> str:
    return "".join(part[:1].upper() + part[1:] for part in name.split("_") if part)


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 1
    name = sys.argv[1]
    if not re.fullmatch(r"[a-z][a-z0-9_]*", name):
        print(f"error: '{name}' is not a valid extension name "
              "(expected lowercase letters, digits, and underscores)")
        return 1
    if name == "hello":
        print("error: template is already named 'hello'")
        return 1

    replacements = [
        ("HELLO", name.upper()),
        ("Hello", camel(name)),
        ("hello", name),
    ]

    paths = sorted(
        p for p in ROOT.rglob("*")
        if p.is_file()
        and not any(part in SKIP_DIRS for part in p.relative_to(ROOT).parts)
        and p.name != "bootstrap-template.py"
    )

    # Rewrite contents first (paths below are renamed afterwards).
    for path in paths:
        if path.suffix not in TEXT_SUFFIXES and path.name not in {"Makefile", ".gitignore"}:
            continue
        text = path.read_text(encoding="utf-8")
        new_text = text
        for old, new in replacements:
            new_text = new_text.replace(old, new)
        if new_text != text:
            path.write_text(new_text, encoding="utf-8")
            print(f"updated {path.relative_to(ROOT)}")

    # Rename files/dirs containing the placeholder, deepest first so
    # parent renames do not invalidate child paths.
    candidates = sorted(
        (p for p in ROOT.rglob("*hello*") if "hello" in p.name),
        key=lambda p: len(str(p)),
        reverse=True,
    )
    for path in candidates:
        if any(part in SKIP_DIRS for part in path.relative_to(ROOT).parts):
            continue
        new_name = path.name.replace("hello", name)
        target = path.with_name(new_name)
        path.rename(target)
        print(f"renamed {path.relative_to(ROOT)} -> {target.relative_to(ROOT)}")

    print(f"bootstrapped template as '{name}'; now run 'make test' to build and verify it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
