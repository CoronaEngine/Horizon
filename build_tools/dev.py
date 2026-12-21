from __future__ import annotations

import argparse
import sys
from pathlib import Path

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from build_tools.paths import REPO_ROOT
from build_tools.binary_dependencies import ensure_binary_dependencies
from build_tools.git_submodules import ensure_submodules
from build_tools.git_tool import ensure_git
from build_tools.ninja_tool import ensure_ninja
from build_tools.workflow import (
    CONFIGURATIONS,
    DEFAULT_CONFIGURATION,
    DEFAULT_TARGET_FAMILY,
    CommandError,
    TARGET_FAMILIES,
    build_dir,
    cached_ninja,
    clean_repo,
    cmake_build,
    cmake_configure,
    run_command,
    safe_remove,
    write_build_environment,
)


DEFAULT_TARGET = "HorizonExamples"
TRACE_TEST_TARGETS = {"ocarina-trace-mode-tests", "test-trace-modes"}
FEATURE_CMAKE_OPTIONS = {
    "&:with_ocarina=True": "-DHORIZON_BUILD_OCARINA=ON",
    "&:with_ocarina_tests=True": "-DHORIZON_BUILD_OCARINA_TESTS=ON",
    "&:with_tests=True": "-DHORIZON_BUILD_TESTS=ON",
}


def target_family_for_target(target: str) -> str:
    if target in {"Horizon", "HorizonPackageArtifacts", "horizon-test-hardware"}:
        return "engine"
    if target in {
        "HorizonExamples", "OcarinaRasterizationExample", "OcarinaRasterReadbackBenchmark", "OcarinaRasterScene"
    }:
        return "examples"
    if target == "ocarina-tests" or target in TRACE_TEST_TARGETS or target.startswith("test-"):
        return "ocarina-tests"
    if target.startswith("horizon-hotfix"):
        return "core"
    if target.startswith("ocarina"):
        return "ocarina"
    return "core"


def target_family_for_targets(targets: list[str]) -> str:
    if not targets:
        return DEFAULT_TARGET_FAMILY

    families = {target_family_for_target(target) for target in targets}
    if "examples" in families:
        families.difference_update({"engine", "ocarina"})
    if families & {"examples", "engine"} and "core" in families:
        core_targets = (target for target in targets if target_family_for_target(target) == "core")
        if all(target == "horizon-tests" or target.startswith("horizon-test-") for target in core_targets):
            families.remove("core")
    if len(families) != 1:
        choices = ", ".join(sorted(families))
        raise ValueError(
            f"Targets require different dependency families ({choices}). "
            "Configure and build one target family at a time."
        )
    return families.pop()


def feature_cmake_options(extra_options: list[str] | None = None, targets: list[str] | None = None) -> list[str]:
    options = [FEATURE_CMAKE_OPTIONS[option] for option in dict.fromkeys(extra_options or [])]
    if TRACE_TEST_TARGETS.intersection(targets or []):
        options.append("-DHORIZON_BUILD_TRACE_MODE_TESTS=ON")
    return options


def install(
    configuration: str,
    target_family: str,
    *,
    extra_options: list[str] | None = None,
    update: bool = False,
) -> None:
    del update
    ensure_submodules(REPO_ROOT)
    if target_family in {"examples", "ocarina", "ocarina-tests"} or "&:with_ocarina=True" in (extra_options or []):
        ensure_binary_dependencies(REPO_ROOT)
    write_build_environment(REPO_ROOT, configuration, target_family)


def execute(args: argparse.Namespace) -> None:
    targets = args.targets or [DEFAULT_TARGET]
    configuration = args.configuration
    target_family = args.target_family or target_family_for_targets(targets)
    cmake_options = feature_cmake_options(args.extra_options, targets)
    if args.command != "clean":
        ensure_git()
    if args.command in {"install", "_bootstrap", "configure", "build", "build-fast", "rebuild", "update"}:
        ensure_ninja(cached_ninja(REPO_ROOT, configuration, target_family))

    if args.command == "status":
        run_command(("git", "status", "--short", "--branch"), cwd=REPO_ROOT)
        run_command(("git", "submodule", "status", "--recursive"), cwd=REPO_ROOT)
        run_command(("cmake", "--list-presets"), cwd=REPO_ROOT)
    elif args.command in {"install", "_bootstrap"}:
        install(configuration, target_family, extra_options=args.extra_options)
    elif args.command == "configure":
        install(configuration, target_family, extra_options=args.extra_options)
        cmake_configure(REPO_ROOT, configuration, target_family, cmake_options)
    elif args.command == "build":
        install(configuration, target_family, extra_options=args.extra_options)
        cmake_configure(REPO_ROOT, configuration, target_family, cmake_options)
        cmake_build(REPO_ROOT, configuration, targets, target_family)
    elif args.command == "build-fast":
        cmake_build(REPO_ROOT, configuration, targets, target_family)
    elif args.command == "rebuild":
        safe_remove(REPO_ROOT, build_dir(REPO_ROOT, configuration, target_family))
        install(configuration, target_family, extra_options=args.extra_options)
        cmake_configure(REPO_ROOT, configuration, target_family, cmake_options)
        cmake_build(REPO_ROOT, configuration, targets, target_family)
    elif args.command == "update":
        install(configuration, target_family, extra_options=args.extra_options, update=True)
        cmake_configure(REPO_ROOT, configuration, target_family, cmake_options)
    elif args.command == "clean":
        clean_repo(REPO_ROOT)
    else:
        raise RuntimeError(f"Unsupported command: {args.command}")


def create_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Horizon developer workflow")
    parser.add_argument(
        "command",
        nargs="?",
        default="status",
        choices=("status", "install", "configure", "build", "build-fast", "rebuild", "update", "clean", "_bootstrap"),
    )
    parser.add_argument("targets", nargs="*")
    parser.add_argument(
        "--configuration",
        choices=CONFIGURATIONS,
        default=DEFAULT_CONFIGURATION,
    )
    parser.add_argument(
        "--target-family",
        choices=TARGET_FAMILIES,
        help="Configure a named target family instead of inferring it from the build target.",
    )
    for feature in ("ocarina", "ocarina_tests", "tests"):
        parser.add_argument(
            f"--with-{feature.replace('_', '-')}",
            action="append_const",
            const=f"&:with_{feature}=True",
            dest="extra_options",
            help=f"Include {feature.replace('_', ' ')} alongside the selected target family.",
        )
    return parser


def main(argv: list[str] | None = None) -> int:
    try:
        execute(create_parser().parse_args(argv))
        return 0
    except CommandError as error:
        print(f"[ERROR] {error}", file=sys.stderr)
        return error.returncode
    except (OSError, RuntimeError, ValueError) as error:
        print(f"[ERROR] {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
