"""Check peak Instar compiler RSS on 50k- and 100k-line module trees."""

import os
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

COMPILER = Path(__file__).resolve().parents[1] / "bin" / "instarc"
LIMIT = 256 * 1024**2


def fixture(root, module_count):
    sources = root / "packages" / "fixture" / "src" / "parts"
    sources.mkdir(parents=True)
    app = root / "apps" / "sample"
    app.mkdir(parents=True)
    imports = []
    for index in range(module_count):
        name = f"part_{index:03}"
        imports.append(f"import fixture::parts::{name}")
        with (sources / f"{name}.ins").open("w") as file:
            for number in range(100):
                public = "pub " if number == 0 else ""
                file.write(
                    f"{public}fn step_{number}(seed: Int) -> Int\n"
                    "  let a = seed + 3\n"
                    "  let b = a * 5\n"
                    "  let c = b % 17\n"
                    "  let d = c + 9\n"
                    "  let e = d * 2\n"
                    "  let f = e - 7\n"
                    "  let g = f + 100\n"
                    "  let h = g - 5\n"
                    "  h\n"
                )
    last = f"part_{module_count - 1:03}"
    main = f"fn main() -> Unit {{ assert(part_000::step_0(1) == {last}::step_0(1)); }}"
    (app / "main.ins").write_text("\n".join([*imports, main, ""]))
    return app


def peak_rss(command, app):
    actions = [(os.POSIX_SPAWN_OPEN, 1, os.devnull, os.O_WRONLY, 0)]
    pid = os.posix_spawn(COMPILER, [COMPILER, command, app], os.environ, file_actions=actions)
    _, status, usage = os.wait4(pid, 0)
    exit_code = os.waitstatus_to_exitcode(status)
    if exit_code:
        raise SystemExit(f"instar {command} exited {exit_code}")
    return usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)


def main():
    with TemporaryDirectory(prefix="instar-scale-") as temporary:
        for modules in (50, 100):
            app = fixture(Path(temporary) / str(modules), modules)
            for command in ("check", "emit"):
                rss = peak_rss(command, app)
                print(f"{modules * 1000:,} LOC {command} used {rss / 1024**2:.1f} MiB", flush=True)
                if rss > LIMIT:
                    raise SystemExit("compiler exceeded the 256 MiB RSS limit")


if __name__ == "__main__":
    main()
