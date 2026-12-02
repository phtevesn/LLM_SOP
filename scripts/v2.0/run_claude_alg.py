#!/usr/bin/env python3
"""Build and sequentially run both v2.0 Claude SOP solvers on listed instances."""

from __future__ import annotations

import argparse
import csv
from datetime import datetime, timezone
import math
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[2]
DEFAULT_OUTPUT = ROOT / "results" / "llm-env-resultsv2.0"
DEFAULT_INSTANCES = DEFAULT_OUTPUT / "instances.txt"
SOLVERS = {
    name: ROOT / "llm-algorithms" / "v2.0" / f"v2.0-{name}"
    for name in ("claude-desc", "claude-paper")
}
HEADER = ["Instance", "Instance Size", "Time", "Enumerated Nodes",
          "Best Cost", "Best Path", "Optimal"]


def read_instances(path: Path) -> list[Path]:
    """Read directory headings followed by instance names, as in older runners."""
    current_dir: Path | None = None
    instances: list[Path] = []
    errors: list[str] = []
    for line_number, line in enumerate(path.read_text().splitlines(), 1):
        raw = line.strip()
        if not raw or raw.startswith("#"):
            continue
        if raw.startswith(("/", "~")):
            current_dir = Path(raw).expanduser()
            if not current_dir.is_dir():
                errors.append(f"{path}:{line_number}: directory not found: {current_dir}")
            continue
        if current_dir is None:
            errors.append(f"{path}:{line_number}: instance appears before a directory: {raw}")
            continue
        candidate = current_dir / raw
        if candidate.suffix != ".sop":
            candidate = Path(str(candidate) + ".sop")
        if not candidate.is_file():
            errors.append(f"{path}:{line_number}: instance not found: {candidate}")
        else:
            instances.append(candidate.resolve())
    if errors:
        raise ValueError("\n".join(errors))
    if not instances:
        raise ValueError(f"No instances found in {path}")
    return instances


def execute(command: list[str], stdout: Path, stderr: Path,
            timeout: float) -> tuple[str, int, float]:
    started = time.monotonic()
    with stdout.open("w") as out, stderr.open("w") as err:
        err.write("$ " + shlex.join(command) + "\n\n")
        err.flush()
        try:
            result = subprocess.run(command, cwd=ROOT, stdout=out, stderr=err,
                                    timeout=timeout, check=False)
            status = "ok" if result.returncode == 0 else "failed"
            code = result.returncode
        except subprocess.TimeoutExpired:
            err.write(f"\nExternal timeout after {timeout:g} seconds.\n")
            status, code = "external_timeout", 124
        except OSError as exc:
            err.write(f"\n{exc}\n")
            status, code = "failed", 127
    return status, code, time.monotonic() - started


def build_command(compiler: str, source_dir: Path, binary: Path) -> list[str]:
    return [compiler, "-O3", "-march=native", "-std=c++17", "-pthread",
            *map(str, sorted((source_dir / "src").glob("*.cpp"))),
            "-o", str(binary)]


def solver_command(binary: Path, instance: Path, output: Path,
                   threads: int, time_limit: float) -> list[str]:
    return [str(binary), str(instance), "--time-limit", str(time_limit),
            "--threads", str(threads), "--output", str(output)]


def read_result(path: Path, instance: Path) -> list[str]:
    with path.open(newline="") as stream:
        rows = list(csv.reader(stream))
    if len(rows) != 2 or rows[0] != HEADER or len(rows[1]) != len(HEADER):
        raise ValueError(f"expected one standard CSV result in {path}")
    if rows[1][0] != instance.name:
        raise ValueError(f"result instance {rows[1][0]!r} does not match {instance.name!r}")
    return rows[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--instances", type=Path, default=DEFAULT_INSTANCES)
    parser.add_argument("--output-dir", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--threads", type=int, default=32,
                        help="worker threads per solver (default: 32)")
    parser.add_argument("--time-limit", type=float, default=3600,
                        help="seconds per instance per solver (default: 3600)")
    parser.add_argument("--timeout-grace", type=float, default=60,
                        help="extra seconds allowed for shutdown (default: 60)")
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--dry-run", action="store_true",
                        help="validate inputs and print commands without building or running")
    args = parser.parse_args()
    if args.threads < 1:
        parser.error("--threads must be positive")
    if not math.isfinite(args.time_limit) or args.time_limit <= 0:
        parser.error("--time-limit must be finite and positive")
    if not math.isfinite(args.timeout_grace) or args.timeout_grace < 0:
        parser.error("--timeout-grace must be finite and nonnegative")
    compiler = shutil.which(args.compiler)
    if compiler is None:
        parser.error(f"C++ compiler not found: {args.compiler}")
    for source_dir in SOLVERS.values():
        if not (source_dir / "src" / "main.cpp").is_file():
            parser.error(f"solver sources not found: {source_dir}")
    try:
        instances = read_instances(args.instances.resolve())
    except (OSError, ValueError) as exc:
        parser.error(str(exc))

    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    run_dir = (args.output_dir / f"run-{stamp}").resolve()
    print(f"{len(instances)} instances x {len(SOLVERS)} solvers; "
          f"{args.threads} threads; {args.time_limit:g}s per instance per solver")
    print(f"Results: {run_dir}", flush=True)
    if not args.dry_run:
        run_dir.mkdir(parents=True, exist_ok=False)
        shutil.copyfile(args.instances, run_dir / "instances.txt")

    failed = False
    for name, source_dir in SOLVERS.items():
        solver_dir = run_dir / name
        binary = solver_dir / "sop_solver"
        build = build_command(compiler, source_dir, binary)
        if args.dry_run:
            print("BUILD", shlex.join(build))
            for index, instance in enumerate(instances, 1):
                output = solver_dir / f"{index:03d}-{instance.name}.csv"
                print(shlex.join(solver_command(binary, instance, output,
                                               args.threads, args.time_limit)))
            continue

        solver_dir.mkdir()
        print(f"[{name}] building", flush=True)
        status, code, _ = execute(build, solver_dir / "build.stdout.log",
                                 solver_dir / "build.stderr.log", 600)
        if status != "ok":
            print(f"[{name}] build {status} (exit {code}); "
                  f"see {solver_dir / 'build.stderr.log'}", file=sys.stderr)
            failed = True
            continue

        with (run_dir / f"{name}.csv").open("w", newline="") as aggregate:
            writer = csv.writer(aggregate)
            writer.writerow(HEADER)
            aggregate.flush()
            for index, instance in enumerate(instances, 1):
                prefix = solver_dir / f"{index:03d}-{instance.name}"
                output = Path(str(prefix) + ".csv")
                command = solver_command(binary, instance, output,
                                         args.threads, args.time_limit)
                print(f"[{name}] {index}/{len(instances)}: {instance.name}", flush=True)
                status, code, elapsed = execute(
                    command, Path(str(prefix) + ".stdout.log"),
                    Path(str(prefix) + ".stderr.log"),
                    args.time_limit + args.timeout_grace)
                if status != "ok":
                    print(f"[{name}] {instance.name}: {status} "
                          f"(exit {code}, {elapsed:.1f}s); see {prefix}.stderr.log",
                          file=sys.stderr)
                    failed = True
                    continue
                try:
                    writer.writerow(read_result(output, instance))
                    aggregate.flush()
                except (OSError, ValueError, csv.Error) as exc:
                    print(f"[{name}] invalid output for {instance.name}: {exc}",
                          file=sys.stderr)
                    failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130)
