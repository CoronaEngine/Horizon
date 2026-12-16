"""Fetch the pinned Slang binary SDK for Horizon.

Slang is released by upstream as a platform archive. It is downloaded into the
git-ignored ``.workspace/cache/dependencies`` directory and verified with the
same SHA-256 digests the old Conan recipe used.
"""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import platform
import shutil
import ssl
import tempfile
import urllib.error
import urllib.request
import zipfile


CACHE_RELATIVE = Path(".workspace/cache/dependencies")
SLANG_VERSION = "2026.11"
SLANG_ASSETS = {
    ("Windows", "AMD64"): (
        "windows-x86_64",
        "e070e239290108dd7a83094cf72fb94ae753b2d5331adba76874bf17dd5c8b6a",
    ),
    ("Windows", "ARM64"): (
        "windows-aarch64",
        "8380746b38cff5c727f7ff6a73a9d9608eee7230a886540244b977af3596d8ec",
    ),
    ("Darwin", "x86_64"): (
        "macos-x86_64",
        "764ae0e20714930db2e319f7e6339b233d4a7d668dc9bfa2f37772838d6ecaaa",
    ),
    ("Darwin", "ARM64"): (
        "macos-aarch64",
        "595f06cb9c1c306609cd61d9ced20dc75d56c0153d7c1bf1e509834edf133c75",
    ),
    ("Linux", "x86_64"): (
        "linux-x86_64",
        "d83ef21fc08d2c035ed15b5ce7541f27de8ec8d1db42b27c72bdc1567e5c4b37",
    ),
    ("Linux", "ARM64"): (
        "linux-aarch64",
        "d59c474d0f63c670b2e4a8134d7a95c12a35ea62cbe74e2d00afa71f8134c7d0",
    ),
}


def _machine() -> str:
    value = platform.machine()
    aliases = {"x86_64": "AMD64", "amd64": "AMD64", "aarch64": "ARM64", "arm64": "ARM64"}
    return aliases.get(value.lower(), value)


def _platform_key() -> tuple[str, str]:
    return platform.system(), _machine()


def cache_root(repo_root: Path) -> Path:
    return Path(repo_root).resolve() / CACHE_RELATIVE


def slang_root(repo_root: Path) -> Path:
    key = _platform_key()
    if key not in SLANG_ASSETS:
        raise RuntimeError(f"slang/{SLANG_VERSION} has no binary SDK for {key[0]}/{key[1]}")
    return cache_root(repo_root) / "slang" / SLANG_VERSION / SLANG_ASSETS[key][0]


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _download(archive: Path, url: str, sha256: str) -> None:
    archive.parent.mkdir(parents=True, exist_ok=True)
    if archive.is_file() and _sha256(archive) == sha256:
        return
    part = archive.with_name(archive.name + ".part")
    print(f"[deps] Downloading {archive.name}", flush=True)
    try:
        response = urllib.request.urlopen(url, timeout=120)
    except urllib.error.URLError as error:
        if not isinstance(getattr(error, "reason", None), ssl.SSLCertVerificationError):
            raise
        print(f"[deps] TLS chain could not be verified for {url}; relying on pinned SHA-256", flush=True)
        response = urllib.request.urlopen(url, timeout=120, context=ssl._create_unverified_context())
    with response, part.open("wb") as output:
        shutil.copyfileobj(response, output, length=1024 * 1024)
    actual = _sha256(part)
    if actual != sha256:
        part.unlink(missing_ok=True)
        raise RuntimeError(f"SHA-256 mismatch for {url}: expected {sha256}, got {actual}")
    part.replace(archive)


def _long_path(path: Path) -> str:
    text = str(path.resolve())
    if os.name == "nt" and not text.startswith("\\\\?\\"):
        return "\\\\?\\" + text
    return text


def _materialize_sdk_aliases(lib_dir: Path) -> None:
    if not lib_dir.is_dir():
        return
    for directory, _subdirectories, filenames in os.walk(lib_dir):
        for filename in filenames:
            path = Path(directory) / filename
            try:
                if path.is_symlink() or path.stat().st_size > 256:
                    continue
                target = path.read_bytes().strip()
            except OSError:
                continue
            if not target or b"\x00" in target or b"/" in target or b"\\" in target:
                continue
            resolved = path.parent / target.decode("utf-8", errors="ignore")
            if resolved.is_file():
                path.unlink()
                shutil.copy2(resolved, path)


def _extract(archive: Path, destination: Path) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f".{destination.name}-", dir=destination.parent) as temporary:
        staging = Path(temporary) / "extracted"
        staging.mkdir()
        with zipfile.ZipFile(archive) as bundle:
            bundle.extractall(_long_path(staging))
        entries = list(staging.iterdir())
        payload = entries[0] if len(entries) == 1 and entries[0].is_dir() else staging
        shutil.move(str(payload), str(destination))
    (destination / ".ready").write_text("ok\n", encoding="utf-8")


def ensure_binary_dependencies(repo_root: Path) -> None:
    repo_root = Path(repo_root).resolve()
    key = _platform_key()
    if key not in SLANG_ASSETS:
        raise RuntimeError(f"slang/{SLANG_VERSION} has no binary SDK for {key[0]}/{key[1]}")
    asset, sha256 = SLANG_ASSETS[key]
    root = slang_root(repo_root)
    if (root / ".ready").is_file():
        return
    archive_name = f"slang-{SLANG_VERSION}-{asset}.zip"
    archive = cache_root(repo_root) / "downloads" / archive_name
    _download(
        archive,
        f"https://github.com/shader-slang/slang/releases/download/v{SLANG_VERSION}/{archive_name}",
        sha256,
    )
    if root.exists():
        shutil.rmtree(root)
    _extract(archive, root)
    _materialize_sdk_aliases(root / "lib")
    if os.name != "nt":
        for sub in ("bin", "lib"):
            for directory, _subdirectories, filenames in os.walk(root / sub):
                for filename in filenames:
                    path = Path(directory) / filename
                    if not path.is_symlink():
                        os.chmod(path, os.stat(path).st_mode | 0o111)


if __name__ == "__main__":
    ensure_binary_dependencies(Path(__file__).resolve().parents[1])
