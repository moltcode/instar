# Instar agent coding eval

Thirty-six standalone Instar tasks measure whether a first submission compiles and passes black-box checks.

```mermaid
flowchart LR
    P["Task prompt + LLM.md"] --> S["One .ins submission"]
    R["Reference or saved solution"] --> C["instar check"]
    S --> C
    C --> B["Native or JavaScript build"]
    B --> F["Run against fixtures"]
    F --> J["JSON and Markdown scorecards"]
```

## Run the suite

From the repository root, with Python 3 and Instar's normal build dependencies installed:

```sh
make eval-agents
python3 tests/agent_eval/run.py --reference --smoke
python3 tests/agent_eval/run.py --reference --json reference.json --markdown reference.md
```

The six Wave 4 tasks cover flow control and record shorthand, JWT and CSRF
middleware, streamed multipart, keyed DOM lists, typed validation, and SQLite
credentials. The JavaScript task runs under Node.js with a DOM fixture that
checks text, order, and node identity. The validation and credential tasks build
against fresh copies of the bundled packages.

The five-task smoke run covers a CLI, JSON, files, SQLite, and concurrent loopback HTTP. It runs as part of `make test`. The full suite also covers Unicode, CSV, YAML, a small regex grammar, algorithms, run-length encoding, binary frames, SHA-256, ISO-8601 time, typed actors, supervision, and tasks.

## Grade a candidate

Save one source file per task as `<task-id>.ins`, using the directory name under [tasks](tasks) or [wave4](wave4) as the ID. Missing files count as failures.

```sh
python3 tests/agent_eval/run.py --solutions-dir ./solutions --format json
python3 tests/agent_eval/run.py --cmd 'my-agent --prompt-file {prompt} --guide-file {guide} --output {output}'
```

In command mode the runner starts your generator once per task in a fresh directory. It supplies the task contract and `LLM.md` together on stdin. The optional `{prompt}` and `{guide}` placeholders pass separate copies as paths, `{task}` passes the task ID, and `{output}` passes a writable source path. The generator may also emit raw source on stdout. Use an executable on PATH or a command path. The runner splits quoted arguments without a shell. Reference solutions and fixtures stay out of the supplied prompt. Run commands and native submissions you trust, since they execute with your local permissions.

## Read the scores

The **1-shot compile rate** is the fraction of selected tasks that pass both `instar check` and the selected build target. **Pass@1** also requires every case for the task to pass. Each case runs in a fresh directory and asserts exit status and output, with file, SQLite, or loopback request checks where relevant. The cases check observable behavior. Requirements such as using actors or tasks are part of the prompt, and the score does not inspect the program's internal structure.

The reports include per-task generation, check, build, and total execution milliseconds when measured. They record source bytes and lines and token counts for the task prompt, coding guide, and source. The default token metric counts word runs and punctuation separately. For reproducible model token counts, use `--tokenizer cl100k_base` in a Python environment with `tiktoken`:

```sh
uv run --no-project --with tiktoken==0.12.0 python tests/agent_eval/run.py --reference --tokenizer cl100k_base
```

This command grades the Wave 4 tasks with exact `cl100k_base` token counts.

```sh
uv run --no-project --with tiktoken==0.12.0 python tests/agent_eval/run.py --reference --wave4 --tokenizer cl100k_base
```

Reference mode grades both versions of each Wave 4 solution against the same
cases. The prior-style versions use the same APIs with explicit matches,
constructors, and helpers where applicable. Their source token counts describe
the checked-in programs. Model-generated pass@1 requires a generator run with
`--cmd`.

Errors are categorized as `syntax`, `type`, `stdlib`, `runtime`, or `timeout`. Compiler categories use Instar diagnostic codes and message patterns. The task detail identifies the phase and first failure. The runner exits 1 when any selected task fails and accepts per-phase timeout overrides via `--help`.

## Task fixtures

Each task directory has a `prompt.md`, `reference.ins`, and `cases.json`. Cases may supply `args`, `stdin`, and initial UTF-8 `files` relative to the case directory. They expect exit 0 and empty stdout and stderr by default. Use `stdout`, `stderr`, and `exit` for exact expectations, or `json` to compare decoded stdout. `expect_files` checks resulting UTF-8 file contents, `sqlite` queries a resulting database read-only, and `http` serves an ephemeral loopback endpoint and checks the requested paths.
