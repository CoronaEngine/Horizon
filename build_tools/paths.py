"""Repository paths shared by Horizon's build entry points."""

from pathlib import Path


BUILD_TOOLS_ROOT = Path(__file__).resolve().parent
REPO_ROOT = BUILD_TOOLS_ROOT.parent
WORKSPACE_LOCK_DIR = Path("build/.locks")
