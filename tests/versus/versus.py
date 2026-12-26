"""Scorecard: the same small programs in Instar, Python, Go and Rust.

Run it with `make versus` in instar/. Each folder here holds one program per language and
all four must print the same thing. Name programs to run only those: `make versus ONLY=words`.

tokens   o200k_base tokens in the source file
check    `instar check`, `rustc --emit=metadata`; Go has no separate check, so its build stands in
build    the optimized build that is timed below, from a source it has not seen before
run      the fastest run: wall time and CPU time
peak     the largest resident set of those runs

Everything is timed one at a time, up to five samples or two seconds each, so the whole card
takes about a minute. Python runs once: it is the target for tokens, not for speed.
"""

import json
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import nullcontext, suppress
from pathlib import Path

HERE = Path(__file__).resolve().parent
INSTAR = HERE.parent.parent
LANGUAGES = {"instar": "ins", "python": "py", "go": "go", "rust": "rs"}
SAMPLES = 5
SAMPLE_SECONDS = 2
MAX_BYTES = 2 << 30
MAX_SECONDS = 120


class Failed(Exception):
    pass


def group_bytes(pgid):
    listing = subprocess.run(["ps", "-axo", "pgid=,rss="], capture_output=True, text=True).stdout
    rows = (line.split() for line in listing.splitlines())
    return sum(int(rss) * 1024 for group, rss in rows if int(group) == pgid)


def guard(pgid, done, why):
    deadline = time.monotonic() + MAX_SECONDS
    while not done.wait(0.25):
        if time.monotonic() > deadline:
            why.append(f"ran longer than {MAX_SECONDS} s")
        elif group_bytes(pgid) > MAX_BYTES:
            why.append(f"used more than {MAX_BYTES >> 20} MiB")
        if why:
            with suppress(ProcessLookupError):
                os.killpg(pgid, signal.SIGKILL)
            return


def run(command, cwd):
    """Run one command under the caps. Returns its output, wall ms, CPU ms and peak bytes."""
    stats_file = tempfile.TemporaryFile() if sys.platform == "linux" else nullcontext()
    with tempfile.TemporaryFile() as out, stats_file as stats:
        argv = list(map(str, command))
        pass_fds = ()
        if stats is not None:
            pass_fds = (stats.fileno(),)
            argv = [str(INSTAR / "bin/versus-run"), str(stats.fileno()), *argv]
        status, why, wall, usage = guarded_run(argv, cwd, out, pass_fds)
        cpu = (usage.ru_utime + usage.ru_stime) * 1000
        unit = 1 if sys.platform == "darwin" else 1024
        peak = usage.ru_maxrss * unit
        if stats is not None and not why and status == 0:
            stats.seek(0)
            raw_status, wall_ms, cpu_ms, peak_kib = stats.read().split()
            status = os.waitstatus_to_exitcode(int(raw_status))
            wall, cpu, peak = float(wall_ms), float(cpu_ms), int(peak_kib) * 1024
        out.seek(0)
        text = out.read().decode(errors="replace")
    if why or status:
        reason = why[0] if why else f"exit {status}"
        raise Failed(f"{' '.join(map(str, command))}: {reason}\n{text[-2000:]}")
    return text, wall, cpu, peak


def guarded_run(argv, cwd, out, pass_fds):
    start = time.perf_counter()
    child = subprocess.Popen(
        argv, cwd=cwd, stdout=out, stderr=out, start_new_session=True, pass_fds=pass_fds
    )
    done, why = threading.Event(), []
    watcher = threading.Thread(target=guard, args=(child.pid, done, why))
    watcher.start()
    try:
        _, status, usage = os.wait4(child.pid, 0)
        wall = (time.perf_counter() - start) * 1000
        child.returncode = os.waitstatus_to_exitcode(status)
    finally:
        done.set()
        watcher.join()
    return child.returncode, why, wall, usage


def write_inputs(folder):
    """The same text every time: 200,000 words from 5,000, and 100,000 ledger lines."""
    pick = random.Random(7)
    syllables = [a + b for a in "bdfgklmnprst" for b in "aeiou"]
    vocabulary = sorted({"".join(pick.choices(syllables, k=pick.randint(2, 4))) for _ in range(6000)})
    pick.shuffle(vocabulary)
    vocabulary = vocabulary[:5000]
    weights = [1 / (rank + 10) for rank in range(len(vocabulary))]
    words = pick.choices(vocabulary, weights, k=200_000)
    lines = []
    for i in range(0, len(words), 12):
        row = words[i : i + 12]
        sep = "  " if (i // 12) % 17 == 0 else ("\t" if (i // 12) % 29 == 0 else " ")
        lines.append(sep.join(row))
    (folder / "words.txt").write_text("\n".join(lines) + "\n")
    accounts = vocabulary[:200]
    rows = [f"{pick.choice(accounts)},{pick.randint(-5000, 9000)}" for _ in range(100_000)]
    for i in range(0, len(rows), 997):
        rows[i] = pick.choice(["", "no amount", "cash,ten", "a,b,c"])
    (folder / "ledger.txt").write_text("\n".join(rows) + "\n")


def toolchains():
    """The real compilers. A version manager's shim would add its own start-up to every sample."""

    def ask(*command):
        try:
            found = subprocess.run(command, cwd=INSTAR, capture_output=True, text=True, check=True)
        except (OSError, subprocess.CalledProcessError) as error:
            detail = getattr(error, "stderr", None) or str(error)
            raise SystemExit(f"make versus needs {command[0]}: {detail.strip()}")
        return Path(found.stdout.strip())

    go = ask(os.environ.get("GO", "go"), "env", "GOROOT") / "bin/go"
    rustc = ask(os.environ.get("RUSTC", "rustc"), "--print", "sysroot") / "bin/rustc"
    return INSTAR / "bin/instarc", go, rustc


def commands(language, source, binary):
    """The check, the optimized build and the run of one program."""
    instarc, go, rustc = TOOLS
    if language == "instar":
        return [instarc, "check", source], [instarc, "build", source, "--release", "-o", binary], [binary]
    if language == "go":
        build = [go, "build", "-o", binary, source]
        return build, build, [binary]
    if language == "rust":
        edition = [rustc, "--edition=2024"]
        check = [*edition, "--emit=metadata", "-o", f"{binary}.rmeta", source]
        return check, [*edition, "-O", "-o", binary, source], [binary]
    return None, None, [sys.executable, source]


def fresh_copy(original, folder, comment, label):
    """A source no build cache has seen, so every sample compiles it."""
    copy = folder / f"{label}{original.suffix}"
    copy.write_text(f"{original.read_text()}{comment} {label} {time.time_ns()}\n")
    return copy


def sample(command_for, limit=SAMPLES):
    """The fastest sample and the largest peak."""
    samples = []
    start = time.monotonic()
    while len(samples) < limit and (len(samples) < 2 or time.monotonic() - start < SAMPLE_SECONDS):
        samples.append(run(command_for(len(samples)), INSTAR))
    return min(samples, key=lambda taken: taken[1]), max(taken[3] for taken in samples)


def measure(program, language, scratch):
    source = HERE / program / f"{program}.{LANGUAGES[language]}"
    folder = scratch / program / language
    folder.mkdir(parents=True)
    binary = folder / "program"
    comment = "#" if language == "python" else "//"
    row = {"check": None, "build": None}
    if language != "python":
        for step, index in (("check", 0), ("build", 1)):

            def command_for(i):
                return commands(language, fresh_copy(source, folder, comment, f"{step}{i}"), binary)[index]

            row[step] = sample(command_for)[0][1]
    command = commands(language, source, binary)[2]
    text = scratch / f"{program}.txt"
    if text.exists():
        command = [*command, text]
    best, row["peak"] = sample(lambda _: command, 1 if language == "python" else SAMPLES)
    row["run"], row["cpu"] = best[1], best[2]
    return row, best[0]


def count_tokens(programs):
    import tiktoken

    encoding = tiktoken.get_encoding("o200k_base")
    return {
        (program, language): len(encoding.encode((HERE / program / f"{program}.{suffix}").read_text()))
        for program in programs
        for language, suffix in LANGUAGES.items()
    }


def show(value, scale=1):
    if value is None:
        return "-"
    value /= scale
    return f"{value:.0f}" if value >= 100 else f"{value:.1f}"


def print_row(name, language, row):
    cells = [row["tokens"], show(row["check"]), show(row["build"]), show(row["run"]), show(row["cpu"])]
    cells.append(show(row["peak"], 1 << 20))
    print(f"{name:<8} {language:<7}" + "".join(f"{cell:>10}" for cell in cells))


def ratios(results, programs):
    """Instar divided by the language it is held to. Above 1.0 is a gap."""
    targets = [
        ("tokens", "python", "tokens"),
        ("check", "go", "check"),
        ("build", "go", "build"),
        ("run", "rust", "run"),
        ("cpu", "rust", "cpu"),
        ("peak", "rust", "peak"),
    ]
    print("\nInstar / target" + "".join(f"{f'{name}/{other}':>14}" for name, other, _ in targets))
    for program in programs:
        cells = []
        for _, other, key in targets:
            cells.append(results[program]["instar"][key] / results[program][other][key])
        print(f"{program:<13}" + "".join(f"{f'{cell:.2f}x':>14}" for cell in cells))


TOOLS = toolchains()


def main():
    every = sorted(path.name for path in HERE.iterdir() if (path / f"{path.name}.ins").exists())
    programs = sys.argv[1:] or every
    unknown = set(programs) - set(every)
    if unknown:
        raise SystemExit(f"unknown program: {', '.join(sorted(unknown))}. There are: {', '.join(every)}")
    scratch = Path(tempfile.mkdtemp(prefix="instar-versus-"))
    results, wrong = {}, []
    try:
        write_inputs(scratch)
        print(f"{'':<16}{'tokens':>10}{'check ms':>10}{'build ms':>10}{'run ms':>10}{'cpu ms':>10}{'peak MiB':>10}")
        tokens = count_tokens(programs)
        for program in programs:
            outputs = {}
            results[program] = {}
            for language in LANGUAGES:
                row, outputs[language] = measure(program, language, scratch)
                row["tokens"] = tokens[program, language]
                results[program][language] = row
                print_row(program, language, row)
                sys.stdout.flush()
            wrong += [f"{program}: {name} printed\n{text}" for name, text in outputs.items() if text != outputs["python"]]
        ratios(results, programs)
    except Failed as failure:
        raise SystemExit(f"FAIL {failure}")
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    if os.environ.get("VERSUS_JSON"):
        Path(os.environ["VERSUS_JSON"]).write_text(json.dumps(results, indent=1))
    if wrong:
        raise SystemExit("FAIL outputs differ from Python's\n" + "\n".join(wrong))
    print("\nPASS all four languages printed the same results")


main()
