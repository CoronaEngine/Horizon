"""Reuse the Git found on PATH.

Git is a system prerequisite: the build resolves the workspace state with real Git
commands, and there is no PyPI distribution that provides a ``git`` executable
worth depending on. The build therefore never installs it; it only fails with an
actionable message when it is missing.
"""

from __future__ import annotations
import os
from pathlib import Path
import shutil
import subprocess


def find_git(prefix: Path | None = None, *, environment_only: bool = False) -> Path | None:
    """Return a usable Git, or None.

    ``prefix`` stays part of the signature so callers (and tests) that describe an
    environment can still ask "which Git belongs to this environment"; it is only
    consulted when ``environment_only`` is set.
    """
    candidates = []
    if not environment_only:
        executable = shutil.which("git")
        if executable:
            candidates.append(Path(executable))
    if prefix is not None:
        relative_paths = ("bin/git", "Scripts/git.exe")
        candidates.extend(Path(prefix) / relative for relative in relative_paths)

    for candidate in dict.fromkeys(candidates):
        if not candidate.is_file():
            continue
        try:
            result = subprocess.run(
                [str(candidate), "--version"], capture_output=True, text=True,
                check=True, timeout=30,
            )
        except (OSError, subprocess.SubprocessError):
            continue
        if result.stdout.startswith("git version "):
            return candidate.resolve()
    return None


def _use_git(executable: Path) -> Path:
    # Installation does not update a running process's PATH. Expose the chosen
    # executable to every Git subprocess, including Conan and recursive clones.
    current = shutil.which("git")
    if current is None or Path(current).resolve() != executable:
        os.environ["PATH"] = str(executable.parent) + os.pathsep + os.environ.get("PATH", "")
    return executable


def ensure_git() -> Path:
    executable = find_git()
    if executable is None:
        raise RuntimeError(
            "Git was not found on PATH. The build needs it to read workspace state and "
            "Conan needs it for source checkouts; install Git "
            "(https://git-scm.com/downloads) and re-run the configure step."
        )
    return _use_git(executable)
