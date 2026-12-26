"""Measure the benchmark apps and the native executables produced from the Rust fixtures."""

import argparse
import csv
import json
import os
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from collections import defaultdict
from contextlib import suppress
from pathlib import Path

LIBRARIES = Path(__file__).resolve().parents[2]
ROOT = LIBRARIES.parent
INSTAR = ROOT / "instar"
FIXTURES = {
    "trees": (ROOT / "tests/versus/trees/trees.rs", "2621420\n"),
    "subset": (LIBRARIES / "packages/rs2ins/tests/subset.rs", "{λ}: 3 2.5 12 6 13 2 9 14\n"),
}
METRICS = ("bytes", "lines", "tokens", "check ms", "build ms", "run ms", "peak MiB")


def execute(argv, pass_fds=()):
    with subprocess.Popen(
        argv, cwd=ROOT, pass_fds=pass_fds, start_new_session=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8",
    ) as child:
        try:
            stdout, stderr = child.communicate(timeout=120)
        except subprocess.TimeoutExpired:
            with suppress(ProcessLookupError):
                os.killpg(child.pid, signal.SIGKILL)
            child.communicate()
            raise RuntimeError(f"{argv[0]} timed out") from None
        return child.returncode, stdout, stderr


def timed(argv):
    if sys.platform == "linux":
        with tempfile.TemporaryFile() as stats:
            fd = stats.fileno()
            status, stdout, stderr = execute([ROOT / "bin/versus-run", str(fd), *argv], (fd,))
            if status == 0:
                stats.seek(0)
                raw_status, wall, _, peak = stats.read().split()
                status = os.waitstatus_to_exitcode(int(raw_status))
                ms, mib = float(wall), int(peak) / 1024
    else:
        start = time.perf_counter()
        command = ["/usr/bin/time", "-l", *argv] if sys.platform == "darwin" else argv
        status, stdout, stderr = execute(command)
        ms = (time.perf_counter() - start) * 1000
        mib = next((int(line.split()[0]) / (1 << 20) for line in stderr.splitlines()
                    if line.endswith("maximum resident set size")), None)
    if status:
        command = " ".join(map(str, argv))
        raise RuntimeError(f"{command} exited {status}\n{stdout}{stderr}")
    return stdout, ms, mib


def rust_tool():
    command = os.environ.get("RUSTC", "rustc")
    if not shutil.which(command):
        return None
    status, stdout, _ = execute([command, "--print", "sysroot"])
    return None if status else Path(stdout.strip()) / "bin/rustc"


def tokenizer():
    try:
        import tiktoken
        return tiktoken.get_encoding("o200k_base")
    except (ImportError, OSError) as error:
        print(f"Tokenizer unavailable ({type(error).__name__}). Reporting bytes and lines.")
        return None


def source_size(paths, encoding):
    texts = [path.read_bytes() for path in paths]
    tokens = (
        sum(len(encoding.encode_ordinary(text.decode("utf-8"))) for text in texts)
        if encoding is not None else None
    )
    return sum(map(len, texts)), sum(len(text.splitlines()) for text in texts), tokens


def measure(source, binary, run_args, samples, sizes, rust=None, verify=None):
    if rust is None:
        check = [INSTAR, "check", source]
        build = [INSTAR, "build", source, "--release", "-o", binary]
    else:
        check = [rust, "--emit=metadata", source, "-o", binary.with_suffix(".rmeta")]
        build = [rust, "-O", source, "-o", binary]
    _, check_ms, _ = timed(check)
    _, build_ms, _ = timed(build)
    runs = [timed([binary, *run_args]) for _ in range(samples)]
    if verify is not None:
        for output, _, _ in runs:
            verify(output)
    peak = max((peak for _, _, peak in runs if peak is not None), default=None)
    return (*sizes, check_ms, build_ms, statistics.median(ms for _, ms, _ in runs), peak), runs[0][0]


def write_csv(path, rows):
    groups = defaultdict(lambda: [0, 0])
    bad = 0
    with path.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.writer(stream)
        for i in range(rows):
            if i % 97 == 0:
                writer.writerow(["invalid", "bad"])
                bad += 1
                continue
            key = 'api,"λ"' if i % 11 == 0 else f"worker-{i % 64:02}"
            amount = i * 13 % 101 - 40
            writer.writerow([key, amount])
            groups[key][0] += amount
            groups[key][1] += 1
    top = sorted(groups.items(), key=lambda item: (-item[1][0], item[0]))[:5]
    return {
        "rows": rows, "bad_rows": bad, "filtered_rows": 0, "groups": len(groups),
        "top": [{"key": key, "sum": total, "count": count} for key, (total, count) in top],
    }


def same_output(label, expected, actual):
    if expected != actual:
        raise RuntimeError(f"{label} output mismatch\nexpected {expected!r}\nreceived {actual!r}")


def local_sources(app, packages):
    dirs = [LIBRARIES / "apps" / app, *(LIBRARIES / "packages" / name for name in packages)]
    return [path for directory in dirs for path in sorted((directory / "src").glob("*.ins"))]


def copy_app(scratch, app, sources):
    # A unique comment guarantees a fresh workspace check/build even when its cache slot is reused.
    for source in sources:
        dest = scratch / source.relative_to(LIBRARIES)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(source.read_bytes())
    target = scratch / "apps" / app
    with (target / "src/main.ins").open("a", encoding="utf-8") as main:
        main.write(f"\n// scorecard {scratch.name}\n")
    return target


def scorecard(scratch, samples, smoke, rust, encoding):
    csv_input = scratch / "events.csv"
    expected_csv = write_csv(csv_input, 64 if smoke else 20_000)
    bench_sources = local_sources("bench_libs", ("benchkit", "csvstat", "rs2ins"))
    bench = copy_app(scratch, "bench_libs", bench_sources)
    bench_args = [csv_input, scratch, *(["--smoke"] if smoke else [])]
    bench_row, throughput = measure(
        bench, scratch / "bench_libs", bench_args, samples, source_size(bench_sources, encoding),
    )
    print(throughput, end="")
    results = {"bench_libs (Instar)": bench_row}

    csv_sources = local_sources("csvstat_cli", ("csvstat",))
    csv_app = copy_app(scratch, "csvstat_cli", csv_sources)
    results["csvstat CLI (Instar)"], _ = measure(
        csv_app, scratch / "csvstat", [csv_input], samples, source_size(csv_sources, encoding),
        verify=lambda output: same_output("csvstat", expected_csv, json.loads(output)),
    )
    comparisons = []
    for name, (original, expected) in FIXTURES.items():
        def verify(output):
            same_output(name, expected, output)

        port = scratch / f"{name}.ins"
        port_size = source_size([port], encoding)
        rust_size = source_size([original], encoding)
        with port.open("a", encoding="utf-8") as source:
            source.write(f"\n// scorecard {scratch.name}\n")
        port_row, _ = measure(port, scratch / name, [], samples, port_size, verify=verify)
        results[f"{name}.ins"] = port_row
        rust_row = (*rust_size, None, None, None, None)
        if rust is not None:
            rust_row, _ = measure(
                original, scratch / f"{name}-rust", [], samples, rust_size, rust=rust, verify=verify,
            )
        results[f"{name}.rs"] = rust_row
        comparisons.append((name, port_row, rust_row))
    return results, comparisons


def show(results, comparisons, samples):
    print(f"\nFresh check and release build. Median of {samples} native run(s), largest run RSS.")
    print("App source sizes include local dependencies. Port and Rust sizes count each fixture file.")
    print(f"{'program':<23}" + "".join(f"{metric:>11}" for metric in METRICS))
    for label, row in results.items():
        cells = ["-" if value is None else f"{value:.3f}" if isinstance(value, float) else str(value)
                 for value in row]
        print(f"{label:<23}" + "".join(f"{cell:>11}" for cell in cells))
    print(f"\n{'Instar / Rust':<23}" + "".join(f"{metric:>11}" for metric in METRICS))
    for name, port, rust in comparisons:
        ratios = ["-" if value is None or not baseline else f"{value / baseline:.2f}x"
                  for value, baseline in zip(port, rust)]
        print(f"{name:<23}" + "".join(f"{ratio:>11}" for ratio in ratios))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--smoke", action="store_true", help="small fixture and one run per binary")
    args = parser.parse_args()
    samples = 1 if args.smoke else 3
    try:
        rust = None if args.smoke else rust_tool()
        if rust is None:
            print("Rust comparison uses source sizes. Native Rust timings require a working rustc.")
        encoding = None if args.smoke else tokenizer()
        with tempfile.TemporaryDirectory(prefix="instar-bench-libs-") as folder:
            results, comparisons = scorecard(Path(folder), samples, args.smoke, rust, encoding)
        show(results, comparisons, samples)
    except (OSError, RuntimeError, ValueError) as error:
        raise SystemExit(f"bench-libs: {error}") from None


if __name__ == "__main__":
    main()
