#!/usr/bin/env python3
"""Apply an ordered dependency patch stack without changing an up-to-date tree."""
import filecmp
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile


def git_apply(directory, patch, *options):
    return subprocess.run(
        ["git", "-C", str(directory), "apply", *options, str(patch)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )


def require_success(result, patch, repo):
    if result.returncode:
        sys.stderr.buffer.write(result.stderr)
        raise SystemExit(f"ERROR: {patch.name} does not apply cleanly to {repo}")


def apply_series(repo, patches):
    repo = Path(repo).resolve()
    patches = [Path(p).resolve() for p in patches if Path(p).is_file()]
    if not patches:
        return

    # Older hunks can be modified by later patches. Unwind the whole stack in
    # reverse order on an isolated copy, then replay it in forward order.
    # Only publish changes after the complete stack applies successfully.
    paths = set()
    for patch in patches:
        result = git_apply(repo, patch, "--numstat", "-z")
        require_success(result, patch, repo)
        for entry in result.stdout.split(b"\0"):
            if not entry:
                continue
            path = Path(os.fsdecode(entry.split(b"\t", 2)[2]))
            if path.is_absolute() or ".." in path.parts or not path.parts:
                raise SystemExit(f"ERROR: unsupported path in {patch.name}: {path}")
            paths.add(path)

    with tempfile.TemporaryDirectory(prefix="blikachu-patches-") as tmp:
        temp = Path(tmp)
        for path in paths:
            src = repo / path
            if src.is_file():
                dst = temp / path
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
            elif src.exists():
                raise SystemExit(f"ERROR: expected regular file: {src}")

        for patch in reversed(patches):
            if git_apply(temp, patch, "--reverse", "--check").returncode == 0:
                require_success(git_apply(temp, patch, "--reverse"), patch, repo)

        for patch in patches:
            require_success(git_apply(temp, patch), patch, repo)

        for path in sorted(paths):
            src, dst = temp / path, repo / path
            if not src.exists():
                if dst.exists():
                    dst.unlink()
            elif not dst.exists() or not filecmp.cmp(src, dst, shallow=False) or (
                    stat.S_IMODE(src.stat().st_mode) != stat.S_IMODE(dst.stat().st_mode)):
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
                print(f"Updated patch stack: {repo.name}/{path}")


if __name__ == "__main__":
    apply_series(sys.argv[1], sys.argv[2:])
