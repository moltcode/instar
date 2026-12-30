#!/usr/bin/env python3
"""Grade one standalone Instar program per task against external fixtures."""

import argparse
from collections import Counter
from contextlib import closing, suppress
from dataclasses import asdict, dataclass
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import sqlite3
import subprocess
import tempfile
from threading import Thread
from time import perf_counter
from typing import Optional

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
SMOKE = ("01-sum-cli", "06-json-orders", "14-file-index", "21-sql-inventory", "30-http-fanout")
ERRORS = ("syntax", "type", "stdlib", "runtime", "timeout")
STDLIB_MODULES = {path.stem for path in (ROOT / "stdlib").glob("*.ins")}
CONTRACT = """Write a single standalone Instar source file with fn main() -> Unit.
Use only Instar, its standard library, and any packages named in the task. The grader builds the file and
executes it with the stated arguments, stdin and working directory. Print each
specified output line followed by LF. Stdout and stderr otherwise stay empty.
Unless the task specifies another exit code, exit successfully.
Return raw Instar source without Markdown fences or explanation.
"""


@dataclass
class Result:
    status: int
    elapsed_ms: float
    stdout: bytes = b""
    stderr: bytes = b""
    timed_out: bool = False

    @property
    def ok(self):
        return self.status == 0 and not self.timed_out


@dataclass
class Grade:
    task: str
    prompt_bytes: int
    prompt_tokens: int
    source_bytes: Optional[int] = None
    source_lines: Optional[int] = None
    source_tokens: Optional[int] = None
    compiled: bool = False
    passed: bool = False
    phase: Optional[str] = None
    error: Optional[str] = None
    detail: Optional[str] = None
    cases_passed: int = 0
    cases_total: int = 0
    generation_ms: Optional[float] = None
    check_ms: Optional[float] = None
    compile_ms: Optional[float] = None
    run_ms: Optional[float] = None

    def fail(self, phase, error, detail):
        self.phase = phase
        self.error = error
        self.detail = detail
        return self


def invoke(argv, cwd, timeout, stdin=b""):
    start = perf_counter()
    try:
        process = subprocess.Popen(
            argv, cwd=cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, start_new_session=True,
        )
    except OSError as error:
        return Result(127, (perf_counter() - start) * 1000, stderr=str(error).encode())

    timed_out = False
    try:
        stdout, stderr = process.communicate(stdin, timeout=timeout)
    except subprocess.TimeoutExpired:
        timed_out = True
        with suppress(ProcessLookupError):
            os.killpg(process.pid, signal.SIGKILL)
        stdout, stderr = process.communicate()
    return Result(process.returncode, (perf_counter() - start) * 1000, stdout, stderr, timed_out)


def diagnostic(stderr):
    """Instar shares L003 between most parser and type errors."""
    for line in stderr.decode(errors="replace").splitlines():
        try:
            item = json.loads(line)
        except ValueError:
            continue
        if isinstance(item, dict) and "code" in item and "message" in item:
            return item["code"], item["message"].lower()
    return "", stderr.decode(errors="replace").lower()


def compiler_error(result, phase):
    if result.timed_out:
        return "timeout"
    code, message = diagnostic(result.stderr)
    if code == "L200" or re.search(r"add import std::|\blibrary not found\b|cannot find -l", message):
        return "stdlib"
    unknown = re.match(r"unknown (?:function or method|type) (\w+)::", message)
    if unknown and unknown[1] in STDLIB_MODULES:
        return "stdlib"
    if code in ("L001", "L002") or re.search(
        r"expected (?:'|a deeper line|the end of|an? expression|identifier)|"
        r"unterminated|unclosed block|never closed|indent this line|needs a return type|unexpected token",
        message,
    ):
        return "syntax"
    return "type" if code or phase == "check" else "runtime"


def command_template(template, values):
    # Replace only the documented placeholders, so braces in other arguments are literal.
    return [
        re.sub(r"\{(task|prompt|guide|output)\}", lambda m: str(values[m[1]]), arg)
        for arg in template
    ]


def acquire(args, task, work, prompt, guide, grade, reference):
    if args.reference:
        return reference.read_bytes()
    if args.solutions_dir:
        source = args.solutions_dir / f"{task.name}.ins"
        if source.is_file():
            return source.read_bytes()
        grade.fail("input", "runtime", f"missing candidate {source.name}")
        return None

    prompt_file = work / "prompt.md"
    guide_file = work / "LLM.md"
    output = work / "solution.ins"
    prompt_file.write_text(prompt, encoding="utf-8")
    guide_file.write_text(guide, encoding="utf-8")
    values = dict(task=task.name, prompt=prompt_file, guide=guide_file, output=output)
    argv = command_template(args.cmd, values)
    result = invoke(argv, work, args.generate_timeout, (prompt + "\n" + guide).encode())
    grade.generation_ms = result.elapsed_ms
    if not result.ok:
        error = "timeout" if result.timed_out else "runtime"
        grade.fail("generate", error, result.stderr.decode(errors="replace")[:1800] or f"exit {result.status}")
        return None
    return output.read_bytes() if output.is_file() else result.stdout


def loopback_case(spec):
    """Serve a fixed response and let the grader check what the client sent."""
    requests = []

    class Handler(BaseHTTPRequestHandler):
        timeout = 3

        def do_GET(self):
            requests.append(self.path)
            body = spec["body"].encode()
            self.send_response(spec["status"])
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    server = HTTPServer(("127.0.0.1", 0), Handler)
    thread = Thread(target=server.serve_forever, kwargs={"poll_interval": 0.02})
    thread.start()
    return server, thread, requests


def run_case(command, cwd, timeout, case):
    argv = [*command, *case.get("args", [])]
    stdin = case.get("stdin", "").encode()
    for name, contents in case.get("files", {}).items():
        target = cwd / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(contents.encode())

    if "http" in case:
        server, thread, requests = loopback_case(case["http"])
        try:
            url = f"http://127.0.0.1:{server.server_port}"
            argv = [url if arg == "{url}" else arg for arg in argv]
            result = invoke(argv, cwd, timeout, stdin)
        finally:
            server.shutdown()
            thread.join()
            server.server_close()
        if not result.timed_out and requests != case["http"]["paths"]:
            return result, f"HTTP paths {requests!r}, expected {case['http']['paths']!r}"
    else:
        result = invoke(argv, cwd, timeout, stdin)
    return result, assert_output(case, result, cwd)


def assert_output(case, result, cwd):
    if result.timed_out:
        return "execution timed out"
    if result.status != case.get("exit", 0):
        return f"exit {result.status}, expected {case.get('exit', 0)}; stderr {result.stderr[:500]!r}"
    if "json" in case:
        try:
            actual = json.loads(result.stdout)
        except ValueError:
            return f"invalid JSON on stdout: {result.stdout[:500]!r}"
        # Canonical serialization also distinguishes booleans from numbers.
        if json.dumps(actual, sort_keys=True) != json.dumps(case["json"], sort_keys=True):
            return f"JSON {actual!r}, expected {case['json']!r}"
    elif result.stdout != case.get("stdout", "").encode():
        return f"stdout {result.stdout[:500]!r}, expected {case.get('stdout', '')!r}"

    if result.stderr != case.get("stderr", "").encode():
        return f"stderr {result.stderr[:500]!r}, expected {case.get('stderr', '')!r}"
    for name, contents in case.get("expect_files", {}).items():
        path = cwd / name
        if not path.is_file() or path.read_bytes() != contents.encode():
            return f"wrong or missing contents in {name}"
    if "sqlite" in case:
        spec = case["sqlite"]
        uri = (cwd / spec["file"]).as_uri() + "?mode=ro"
        try:
            with closing(sqlite3.connect(uri, uri=True)) as db:
                rows = [list(row) for row in db.execute(spec["query"])]
        except sqlite3.Error as error:
            return f"cannot read SQLite result: {error}"
        if rows != spec["rows"]:
            return f"SQLite rows {rows!r}, expected {spec['rows']!r}"
    return None


def prepare_build(task, build_dir, source):
    config = task / "build.json"
    spec = json.loads(config.read_text(encoding="utf-8")) if config.is_file() else {}
    packages = spec.get("packages", [])
    if packages:
        program = build_dir / "apps" / "candidate" / "src" / "main.ins"
        program.parent.mkdir(parents=True)
        for package in packages:
            shutil.copytree(ROOT / "libraries" / "packages" / package / "src",
                            build_dir / "packages" / package / "src")
        target = program.parent.parent
    else:
        program = target = build_dir / "main.ins"
    program.write_bytes(source)
    return target, spec.get("target", "native")


def evaluate(args, task, guide, count, baseline=False):
    prompt = CONTRACT + "\n" + (task / "prompt.md").read_text(encoding="utf-8")
    cases = json.loads((task / "cases.json").read_text(encoding="utf-8"))
    grade = Grade(task.name, len(prompt.encode()), count(prompt), cases_total=len(cases))

    with tempfile.TemporaryDirectory(prefix=f"instar-eval-{task.name}-") as directory:
        work = Path(directory).resolve()
        draft = work / "draft"
        draft.mkdir()
        reference = task / ("prior_style.ins" if baseline else "reference.ins")
        source = acquire(args, task, draft, prompt, guide, grade, reference)
        if source is None:
            return grade
        grade.source_bytes = len(source)
        grade.source_lines = len(source.splitlines())
        try:
            grade.source_tokens = count(source.decode())
        except UnicodeDecodeError:
            return grade.fail("input", "syntax", "candidate must be UTF-8")
        if not source.strip():
            return grade.fail("input", "syntax", "empty source")

        build_dir = work / "build"
        build_dir.mkdir()
        target, backend = prepare_build(task, build_dir, source)
        executable = build_dir / ("program.mjs" if backend == "js" else "program")

        check = invoke([args.instar, "check", "--json", target], build_dir, args.compile_timeout)
        grade.check_ms = check.elapsed_ms
        if not check.ok:
            return grade.fail("check", compiler_error(check, "check"), compiler_detail(check, work))

        build_argv = [args.instar, "build", "--json", target, "-o", executable]
        command = [executable]
        if backend == "js":
            build_argv.extend(["--target", "js"])
            harness = build_dir / "verify.mjs"
            shutil.copyfile(task / "verify.mjs", harness)
            command = ["sh", "-c", '. "$1"; node_bin=$(find_node) || exit 127; shift; exec "$node_bin" "$@"',
                       "agent-eval-node", ROOT / "tests" / "node.sh", harness]
        build = invoke(build_argv, build_dir, args.compile_timeout)
        grade.compile_ms = build.elapsed_ms
        if not build.ok:
            return grade.fail("build", compiler_error(build, "build"), compiler_detail(build, work))
        grade.compiled = True
        grade.run_ms = 0.0

        for index, case in enumerate(cases, 1):
            cwd = work / f"case-{index}"
            cwd.mkdir()
            result, failure = run_case(command, cwd, args.run_timeout, case)
            grade.run_ms += result.elapsed_ms
            if failure:
                if grade.error is None:
                    grade.fail("run", "timeout" if result.timed_out else "runtime", f"case {index}: {failure}")
            else:
                grade.cases_passed += 1
        grade.passed = grade.error is None
        return grade


def compiler_detail(result, work):
    detail = result.stderr.decode(errors="replace").strip().replace(str(work) + "/", "")
    return detail[:1800] or f"exit {result.status}"


def markdown(report):
    def cell(value):
        if value is None:
            return "—"
        if isinstance(value, float):
            return f"{value:.1f}"
        return str(value)

    totals = report["summary"]
    result = [
        "# Instar agent eval",
        "",
        f"- Mode: {report['mode']}",
        f"- 1-shot compile rate: {totals['compiled']}/{totals['tasks']} ({totals['compile_rate']:.1%})",
        f"- Pass@1: {totals['passed']}/{totals['tasks']} ({totals['pass_at_1']:.1%})",
        "- Errors: " + ", ".join(f"{name} {n}" for name, n in totals["errors"].items()),
        f"- Token method: {report['tokenizer']}. LLM.md: {report['guide_tokens']} tokens.",
        "",
        "| Task | Result | Cases | Generate ms | Check ms | Build ms | Run ms | Prompt tokens | Source tokens | Source bytes | Source lines |",
        "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in report["tasks"]:
        status = "pass" if row["passed"] else f"{row['phase']}: {row['error']}"
        cases = f"{row['cases_passed']}/{row['cases_total']}"
        metrics = [row[key] for key in (
            "generation_ms", "check_ms", "compile_ms", "run_ms", "prompt_tokens",
            "source_tokens", "source_bytes", "source_lines",
        )]
        result.append("| " + " | ".join(map(cell, [row["task"], status, cases, *metrics])) + " |")
    failures = [row for row in report["tasks"] if row["detail"]]
    if failures:
        result.extend(["", "## First failure per task", ""])
    for row in failures:
        result.append(f"- **{row['task']}** — {row['detail'].splitlines()[0]}")
    comparison = report.get("wave4_comparison")
    if comparison:
        result.extend(["", "## Wave 4 reference comparison", "",
                       "| Task | Wave 4 pass | Prior-style pass | Wave 4 source tokens | Prior-style source tokens |",
                       "| --- | --- | --- | ---: | ---: |"])
        for row in comparison:
            current, prior = row["current"], row["prior_style"]
            result.append(f"| {current['task']} | {current['passed']} | {prior['passed']} | "
                          f"{cell(current['source_tokens'])} | {cell(prior['source_tokens'])} |")
        current = [row["current"] for row in comparison]
        prior = [row["prior_style"] for row in comparison]
        result.extend(["", f"Wave 4 pass@1 **{sum(row['passed'] for row in current)}/{len(current)}**. "
                       f"Prior-style pass@1 **{sum(row['passed'] for row in prior)}/{len(prior)}**.",
                       f"Source tokens total **{sum(row['source_tokens'] or 0 for row in current)}** "
                       f"for Wave 4 and **{sum(row['source_tokens'] or 0 for row in prior)}** for prior style."])
        for row in prior:
            if row["detail"]:
                result.append(f"- **{row['task']} prior style** — {row['detail'].splitlines()[0]}")
    return "\n".join(result) + "\n"


def positive(value):
    seconds = float(value)
    if not 0 < seconds < float("inf"):
        raise argparse.ArgumentTypeError("timeout must be finite and positive")
    return seconds


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--reference", action="store_true", help="grade the bundled reference programs")
    mode.add_argument("--solutions-dir", type=Path, help="grade <task-id>.ins files from this directory")
    mode.add_argument("--cmd", help="run one generator per task; placeholders: {task} {prompt} {guide} {output}")
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--smoke", action="store_true", help="grade five representative tasks")
    selection.add_argument("--wave4", action="store_true", help="grade the six Wave 4 tasks")
    parser.add_argument("--instar", type=Path, default=ROOT / "instar", help="Instar executable or wrapper")
    parser.add_argument("--generate-timeout", type=positive, default=120, metavar="SECONDS")
    parser.add_argument("--compile-timeout", type=positive, default=30, metavar="SECONDS")
    parser.add_argument("--run-timeout", type=positive, default=8, metavar="SECONDS")
    parser.add_argument("--tokenizer", choices=["approx", "cl100k_base"], default="approx")
    parser.add_argument("--format", choices=["json", "markdown"], default="markdown", help="stdout format")
    parser.add_argument("--json", type=Path, metavar="FILE", help="also save the JSON scorecard")
    parser.add_argument("--markdown", type=Path, metavar="FILE", help="also save the Markdown scorecard")
    args = parser.parse_args()
    args.instar = args.instar.resolve()
    if not os.access(args.instar, os.X_OK) or not args.instar.is_file():
        parser.error("Instar must be an executable file")
    if args.solutions_dir and not args.solutions_dir.is_dir():
        parser.error("--solutions-dir must be a directory")
    if args.cmd is not None:
        try:
            args.cmd = shlex.split(args.cmd)
        except ValueError as error:
            parser.error(str(error))
        if not args.cmd:
            parser.error("--cmd must contain a command")
        if "/" in args.cmd[0] and "{" not in args.cmd[0]:
            args.cmd[0] = str(Path(args.cmd[0]).resolve())

    if args.tokenizer == "cl100k_base":
        try:
            import tiktoken
        except ImportError:
            parser.error("--tokenizer cl100k_base requires tiktoken")
        encoding = tiktoken.get_encoding("cl100k_base")

        def count(text):
            return len(encoding.encode_ordinary(text))
    else:
        tokens = re.compile(r"\w+|[^\s\w]")

        def count(text):
            return len(tokens.findall(text))

    guide = (ROOT / "LLM.md").read_text(encoding="utf-8")
    tasks = HERE / "tasks"
    wave4 = HERE / "wave4"
    if args.smoke:
        paths = [tasks / name for name in SMOKE]
    elif args.wave4:
        paths = sorted(p for p in wave4.iterdir() if p.is_dir())
    else:
        paths = sorted(p for group in (tasks, wave4) for p in group.iterdir() if p.is_dir())
    if not paths or not all(path.is_dir() for path in paths):
        parser.error("selected task directories are missing")
    rows = [asdict(evaluate(args, task, guide, count)) for task in paths]
    comparison = []
    if args.reference:
        for task, grade in zip(paths, rows):
            if (task / "prior_style.ins").is_file():
                prior = asdict(evaluate(args, task, guide, count, baseline=True))
                comparison.append({"current": grade, "prior_style": prior})
    compiled = sum(row["compiled"] for row in rows)
    passed = sum(row["passed"] for row in rows)
    errors = Counter(row["error"] for row in rows)
    total = len(rows)
    report = {
        "mode": "reference" if args.reference else "directory" if args.solutions_dir else "command",
        "smoke": args.smoke,
        "tokenizer": args.tokenizer,
        "guide_bytes": len(guide.encode()),
        "guide_tokens": count(guide),
        "summary": {
            "tasks": total, "compiled": compiled, "passed": passed,
            "compile_rate": compiled / total, "pass_at_1": passed / total,
            "errors": {error: errors[error] for error in ERRORS},
        },
        "tasks": rows,
        "wave4_comparison": comparison,
    }
    reports = {"json": json.dumps(report, indent=2, ensure_ascii=False) + "\n", "markdown": markdown(report)}
    for fmt in reports:
        path = getattr(args, fmt)
        if path:
            path.write_text(reports[fmt], encoding="utf-8")
    print(reports[args.format], end="")
    return int(passed != total or any(not row["prior_style"]["passed"] for row in comparison))


if __name__ == "__main__":
    raise SystemExit(main())
