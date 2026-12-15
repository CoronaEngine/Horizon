"""Compiler environment for command-line Horizon builds.

The build no longer gets an MSVC environment from Conan. ``dev.py`` and the
CMake bootstrap locate Visual Studio with ``vswhere`` and import the x64
developer environment on Windows when ``cl`` is not already on PATH.
"""
from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess


def _set_environment_value(environment: dict[str, str], name: str, value: str) -> None:
    matches = [key for key in environment if key.casefold() == name.casefold()]
    canonical_name = matches[0] if matches else name
    for key in matches:
        del environment[key]
    environment[canonical_name] = value


def _vswhere() -> Path | None:
    candidates = []
    for variable in ("ProgramFiles(x86)", "ProgramFiles"):
        root = os.environ.get(variable)
        if root:
            candidates.append(Path(root) / "Microsoft Visual Studio/Installer/vswhere.exe")
    candidates.append(Path(shutil.which("vswhere.exe") or "vswhere.exe"))
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def _vcvarsall() -> Path:
    vswhere = _vswhere()
    if vswhere is not None:
        result = subprocess.run(
            [
                str(vswhere), "-latest", "-products", "*",
                "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                "-property", "installationPath",
            ],
            capture_output=True, text=True, check=False, timeout=30,
        )
        installation = result.stdout.strip().splitlines()
        if result.returncode == 0 and installation:
            script = Path(installation[0]) / "VC/Auxiliary/Build/vcvarsall.bat"
            if script.is_file():
                return script
    raise RuntimeError(
        "No Visual Studio x64 C++ toolchain was found. Install Visual Studio "
        "Build Tools with the C++ desktop workload or run from a Developer "
        "Command Prompt where 'cl' is already on PATH."
    )


def visual_studio_environment() -> dict[str, str]:
    """Return the process environment with the x64 MSVC toolchain available."""
    environment = dict(os.environ)
    if os.name != "nt" or shutil.which("cl"):
        return environment
    vcvarsall = _vcvarsall()
    result = subprocess.run(
        f'call "{vcvarsall}" x64 >nul && set', shell=True, text=True,
        capture_output=True, check=False, timeout=120,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        raise RuntimeError(f"Could not initialize the Visual Studio environment: {detail}")
    for line in result.stdout.splitlines():
        separator = line.find("=")
        if separator > 0:
            _set_environment_value(environment, line[:separator], line[separator + 1:])
    return environment
