"""Regression test for overlapping dependency patches and untouched conflicts."""
import subprocess
import sys
import tempfile
from pathlib import Path

tool = Path(__file__).resolve().parents[1] / "tools/apply_patch_series.py"

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    repo = root / "dep"
    repo.mkdir()
    source = repo / "file.c"
    unrelated = repo / "unrelated.txt"
    unrelated.write_text("local edit\n")
    patches = []
    for i, (before, after) in enumerate((("original", "first"), ("first", "second"))):
        patch = root / f"{i}.patch"
        patch.write_text(
            f"--- a/file.c\n+++ b/file.c\n@@ -1 +1 @@\n-{before}\n+{after}\n"
        )
        patches.append(str(patch))

    def apply():
        return subprocess.run([sys.executable, str(tool), str(repo), *patches],
                              capture_output=True, text=True)

    for initial in ("original", "first", "second"):
        source.write_text(initial + "\n")
        mtime = source.stat().st_mtime_ns
        result = apply()
        assert result.returncode == 0, result.stderr
        assert source.read_text() == "second\n"
        if initial == "second":
            assert source.stat().st_mtime_ns == mtime
        assert unrelated.read_text() == "local edit\n"

    source.write_text("conflicting local edit\n")
    mtime = source.stat().st_mtime_ns
    assert apply().returncode != 0
    assert source.read_text() == "conflicting local edit\n"
    assert source.stat().st_mtime_ns == mtime
    print("Patch stacks: clean, partial, already applied, and conflict-preservation cases passed")
