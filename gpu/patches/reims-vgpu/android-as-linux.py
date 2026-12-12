#!/usr/bin/env python3
"""Step 1 of the Android port of reims-vgpu's host library: every place the library's crates
choose their Linux side by `target_os = "linux"` chooses it for Android too. Mechanical, and safe
to run again on a newer commit: a site already rewritten is left alone.

  android-as-linux.py REPO CRATE...
"""
import pathlib
import re
import sys

LINUX = 'target_os = "linux"'
BOTH = 'any(target_os = "linux", target_os = "android")'
# A site already rewritten: the Linux test inside the pair.
DONE = re.compile(r'any\(target_os = "linux", target_os = "android"\)')


def rewrite(text: str) -> tuple[str, int]:
    kept = []
    held = DONE.sub(lambda m: kept.append(m.group(0)) or "\0", text)
    count = held.count(LINUX)
    held = held.replace(LINUX, BOTH)
    return held.replace("\0", BOTH), count


def main() -> int:
    repo = pathlib.Path(sys.argv[1])
    total = 0
    for crate in sys.argv[2:]:
        root = repo / "crates" / crate
        for path in sorted(root.rglob("*")):
            if path.suffix not in (".rs", ".toml") or not path.is_file():
                continue
            text = path.read_text()
            new, count = rewrite(text)
            if count:
                path.write_text(new)
                total += count
                print(f"{count:4} {path.relative_to(repo)}")
    print(f"{total} sites")
    return 0


if __name__ == "__main__":
    sys.exit(main())
