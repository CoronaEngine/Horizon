"""Prepare Horizon's source submodules under third_party/.

Gitlinks in the superproject pin the exact commits; URLs, paths and shallow
clone settings live in ``.gitmodules``. Builds initialize and update the
submodules with a clone depth of one and leave checkout conflicts to Git.
"""
from __future__ import annotations

from pathlib import Path
from typing import Iterable

from build_tools.file_lock import file_lock
from build_tools.paths import WORKSPACE_LOCK_DIR
from build_tools.workflow import run_command


SUBMODULE_CLONE_DEPTH = 1


def ensure_submodules(repo_root: Path, paths: Iterable[str] = ()) -> None:
    root = Path(repo_root).resolve()
    lock_path = root / WORKSPACE_LOCK_DIR / "submodules.lock"
    with file_lock(lock_path):
        command = [
            "git", "-C", root,
            "submodule", "update",
            "--init", "--recursive", "--checkout",
            "--depth", str(SUBMODULE_CLONE_DEPTH),
        ]
        selected = tuple(str(path) for path in paths)
        if selected:
            command.extend(("--", *selected))
        run_command(command, cwd=root)
