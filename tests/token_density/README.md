# Token density benchmark

Run `make all` and then `tests/token_density.sh` for the scorecard or
`tests/token_density.sh --json` for counts. Run `tests/token_density.sh --verify`
with Go 1.25+, Rust 1.85+, and Node.js 22.18+ to build and run the programs
and compare each workload's stdout with Python's. Full-corpus verification
also requires fewer tokens than Python, at least 31% fewer than baseline
Instar and 43% fewer than Rust, and grammar entropy below 0.15 bits.
The benchmark runner uses
`uv` to select Python 3.13 and install pinned tokenizer and parser versions.
Use a checkout with commit `7411e5d` in its local Git history.

```
Pinned tests/versus sources ─┐
Dense Instar and TypeScript ─┼─► BPE token offsets and source structure ─► Scorecard
Fixed workload inputs ──────┴─► Build and run each program ─────────────► Stdout check
```

The six programs cover a concurrent account service, a line ledger, a word
histogram, cellular automata, prime counting, and recursive trees. The original
Instar, Rust, Go, and Python sources are read byte-for-byte from one revision.
The new Instar programs preserve the algorithms and workloads while exercising
the new forms. TypeScript implementations use the Node.js standard library.

| Metric | Measurement |
| --- | --- |
| BPE tokens | Full UTF-8 file including imports, comments, indentation, and final newline. Each file is encoded independently with `cl100k_base` and tiktoken 0.12.0. |
| Delimiter percentage | Share of BPE pieces containing at least one byte in `{}();,`. Each piece counts once, including inside literals or mixed with other bytes. |
| Mean def-use distance | Mean absolute distance in BPE token indices between a callable's definition and each in-file reference. Instar uses compiler-resolved definitions and references. The other languages match unique declared callable names to identifier nodes in the parsed fixtures. This metric covers named callables. Local bindings, ambiguous names and external dependencies are outside its scope. The scorecard reports the number of pairs alongside the mean. |
| AST nodes per token | Tree-sitter named nodes excluding comments, divided by BPE tokens. Node granularity varies by language grammar. The Instar compiler lowers to code without exposing a source AST, so the scorecard leaves those cells empty. |
| Grammar entropy | Conditional Shannon entropy of observed spellings given the operation, in bits per occurrence. Measured families are function body, branch body, record update, and collection callback. The callback count includes parenthesized expression bodies even when the placeholder is nested or the expression is a thunk. Empty method calls are excluded. |
| Stdlib synonym entropy | The same estimator for spellings of fallback, line splitting, word splitting, and tallying. The benchmark groups corresponding compiler-resolved stdlib calls and their operator spellings by operation. |

Entropy measures the variety of spellings the corpus uses. JSON includes each
family's frequencies so a small sample remains visible. Both entropy rows
are Instar-only and track usage rather than the size of the grammar or a
transformer's confidence. Aggregate reductions divide summed token counts.
