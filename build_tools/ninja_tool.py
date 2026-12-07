"""Locate a working Ninja, installing it from PyPI into the project environment.

Ninja is the only build tool that ships as a self-contained wheel, so it belongs
with Conan in ``build_tools/requirements-build.txt`` rather than being a system
prerequisite. A machine that already has Ninja on PATH (or a build directory that
cached one) is still accepted, so existing checkouts keep working.
"""

from __future__ import annotations
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

from build_tools.file_lock import file_lock


def probe_ninja(executable: str | Path) -> bool:
    try:
        result = subprocess.run(
            [str(executable), "--version"], capture_output=True, text=True,
            check=True, timeout=30,
        )
        return re.fullmatch(r"\d+\.\d+(?:\.\d+)?(?:[.+-]\S+)?", result.stdout.strip()) is not None
    except (OSError, subprocess.SubprocessError):
        return False


def _environment_ninja(prefix: Path) -> Path:
    """Where pip installs the Ninja wheel inside an environment."""
    if os.name == "nt":
        return prefix / "Scripts" / "ninja.exe"
    return prefix / "bin" / "ninja"


def find_ninja(prefix: Path, *, cached: str | None = None, environment_only: bool = False) -> Path | None:
    candidates = []
    if not environment_only:
        for value in (cached, shutil.which("ninja")):
            if value:
                candidates.append(Path(shutil.which(value) or value))
    candidates.append(_environment_ninja(prefix))

    for candidate in dict.fromkeys(candidates):
        if candidate.is_file() and probe_ninja(candidate):
            return candidate.resolve()
    return None


def _use_ninja(executable: Path) -> Path:
    current = shutil.which("ninja")
    if current is None or Path(current).resolve() != executable:
        os.environ["PATH"] = str(executable.parent) + os.pathsep + os.environ.get("PATH", "")
    return executable


def ensure_ninja(cached: str | None = None) -> Path:
    prefix = Path(sys.prefix).resolve()
    executable = find_ninja(prefix, cached=cached)
    if executable is not None:
        return _use_ninja(executable)

    # Installing from PyPI is safe to serialize per environment: the same
    # environment may be shared by several presets configuring at once.
    with file_lock(prefix / "horizon-tools.lock"):
        executable = find_ninja(prefix, cached=cached)
        if executable is None:
            print(f"[Ninja] Installing Ninja into {prefix} from PyPI", file=sys.stderr, flush=True)
            try:
                subprocess.run(
                    [sys.executable, "-m", "pip", "install",
                     "--disable-pip-version-check", "--quiet", "ninja>=1.11"],
                    stdout=sys.stderr, check=True,
                )
            except subprocess.CalledProcessError as error:
                raise RuntimeError(
                    f"Installing Ninja into {prefix} failed (exit code {error.returncode}). "
                    "Install it manually with: "
                    f"{sys.executable} -m pip install ninja"
                ) from error
            executable = find_ninja(prefix, environment_only=True)
            if executable is None:
                raise RuntimeError(f"pip finished, but Ninja is not usable in {prefix}")
        return _use_ninja(executable)
