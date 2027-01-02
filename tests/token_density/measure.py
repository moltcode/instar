"""Measure the pinned versus corpus and its dense Instar and TypeScript ports."""

import argparse
import json
import re
import subprocess
import sys
import tempfile
from bisect import bisect_right
from collections import Counter, defaultdict
from itertools import accumulate
from math import log2
from pathlib import Path
from statistics import mean

import tiktoken
import tree_sitter_go
import tree_sitter_python
import tree_sitter_rust
import tree_sitter_typescript
from tree_sitter import Language, Parser

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
BASELINE = "7411e5d20f42fb5adbc12f8da754434257f98d0f"
PROGRAMS = ("bank", "ledger", "life", "primes", "trees", "words")
LANGUAGES = {"baseline": "ins", "instar": "ins", "Rust": "rs", "Go": "go",
             "TypeScript": "ts", "Python": "py"}
PARSERS = {
    "Rust": Parser(Language(tree_sitter_rust.language())),
    "Go": Parser(Language(tree_sitter_go.language())),
    "TypeScript": Parser(Language(tree_sitter_typescript.language_typescript())),
    "Python": Parser(Language(tree_sitter_python.language())),
}
FUNCTIONS = {"function_item", "function_declaration", "function_definition", "method_declaration"}
DELIMITERS = frozenset(b"{}();,")
VERBS = frozenset(b"each map keep find any all count sum sort times".split())
TOKEN_PATTERN = re.compile(rb'//[^\n]*|r?"(?:[^"\\]|\\.)*"|[a-zA-Z_]\w*|::|->|=>|\.\.|\?\?|\|>|\n|\S')
ENCODING = tiktoken.get_encoding("cl100k_base")


def run(*command):
    result = subprocess.run(command, cwd=ROOT, capture_output=True, timeout=120)
    if result.returncode:
        raise SystemExit(f"{' '.join(map(str, command))}\n{result.stderr.decode(errors='replace')}")
    return result.stdout


def get_source(program, language):
    filename = f"{program}.{LANGUAGES[language]}"
    if language in {"instar", "TypeScript"}:
        return (HERE / filename).read_bytes()
    return run("git", "show", f"{BASELINE}:tests/versus/{program}/{filename}")


def descendants(root):
    pending = [root]
    while pending:
        node = pending.pop()
        yield node
        pending.extend(reversed(node.named_children))


def external_source(source, language):
    tree = PARSERS[language].parse(source).root_node
    if tree.has_error:
        raise SystemExit(f"{language} parser rejected benchmark input")

    functions = {}
    for node in descendants(tree):
        if node.type in FUNCTIONS:
            name = node.child_by_field_name("name")
            if name is not None:
                if name.text in functions:
                    raise SystemExit(f"{language} has an ambiguous callable: {name.text!r}")
                functions[name.text] = name.start_byte

    edges = set()
    nodes = 0
    for node in descendants(tree):
        if "comment" not in node.type:
            nodes += 1
        if node.type not in {"identifier", "field_identifier", "property_identifier"}:
            continue
        definition = functions.get(node.text)
        if definition is not None and definition != node.start_byte:
            edges.add((definition, node.start_byte))
    return edges, nodes


def instar_semantics(path, compiler):
    def query(kind):
        rows = json.loads(run(compiler, "query", kind, "--input", path, "--json"))
        return [row for row in rows if row["file"] == str(path)]

    definitions = {r["name"]: r["start_byte"] for r in query("outline") if r["kind"] == "fn"}
    refs = query("refs")
    edges = {(definitions[r["name"]], r["start_byte"]) for r in refs if r["name"] in definitions}
    return edges, refs


def lex(source):
    return [(m.group(), m.start()) for m in TOKEN_PATTERN.finditer(source)
            if not m.group().startswith(b"//")]


def grammar_choices(tokens):
    """Count selected grammar spellings observed in the Instar fixtures."""
    forms = Counter()
    for index, (spelling, _) in enumerate(tokens):
        if spelling in {b"if", b"fn"}:
            endings = {b"{": "braces", b"\n": "indent"}
            group = "branch" if spelling == b"if" else "function body"
            endings.update({b":": "colon"} if spelling == b"if" else
                           {b"=": "equals", b"match": "inline match"})
            depth = 0
            for next_index in range(index + 1, len(tokens)):
                token = tokens[next_index][0]
                if depth == 0 and token in endings:
                    forms[group, endings[token]] += 1
                    break
                if token in {b"(", b"["}:
                    depth += 1
                elif token in {b")", b"]"}:
                    depth -= 1
        elif spelling == b"{" and index + 1 < len(tokens):
            if tokens[index + 1][0] == b"..":
                forms["record update", "spread"] += 1
            elif index and tokens[index - 1][0] == b".":
                forms["record update", "receiver"] += 1
        elif spelling in VERBS and index and tokens[index - 1][0] == b".":
            following = [token for token, _ in tokens[index + 1:index + 3]]
            if following and following[0] in {b"{", b"|"}:
                forms["collection callback", "block"] += 1
            elif len(following) == 2 and following[0] == b"(" and following[1] != b")":
                spelling = "explicit lambda" if following[1] == b"|" else "expression"
                forms["collection callback", spelling] += 1
    return forms


def stdlib_choices(tokens, refs):
    """Count the spellings of selected equivalent APIs by compiler-resolved call name."""
    selected = {"option::unwrap_or": "fallback", "result::unwrap_or": "fallback",
                "text::lines": "lines", "text::words": "words", "list::tally": "tally",
                "split_lines": "lines", "split_words": "words", "List::tally": "tally",
                "Map::entries": "entries", "map::entries": "entries"}
    forms = Counter()
    positions = {offset: i for i, (_, offset) in enumerate(tokens)}
    for row in refs:
        family = selected.get(row["name"])
        if family is None or row["kind"] != "call":
            continue
        index = positions[row["start_byte"]]
        if tokens[index][0] == b"??":
            continue
        prefix = [token for token, _ in tokens[max(0, index - 3):index]]
        if b"|>" in prefix and (prefix[-1] == b"|>" or prefix[-1] == b"::"):
            spelling = "pipeline"
        elif prefix and prefix[-1] == b".":
            spelling = "method"
        else:
            spelling = "qualified call"
        forms[family, spelling] += 1

    forms.update(("fallback", "coalescing") for token, _ in tokens if token == b"??")
    return forms


def entropy(forms):
    """Empirical conditional entropy H(spelling | operation), in bits per occurrence."""
    if not forms:
        return None
    families = defaultdict(Counter)
    for (family, spelling), count in forms.items():
        families[family][spelling] = count
    total = sum(forms.values())
    return sum(count / total * log2(group.total() / count)
               for group in families.values() for count in group.values())


def source_metrics(source, path, language, compiler):
    pieces = ENCODING.decode_tokens_bytes(ENCODING.encode_ordinary(source.decode("utf8")))
    assert b"".join(pieces) == source
    ends = list(accumulate(map(len, pieces)))
    rows = {"tokens": len(pieces), "delimiter_tokens": sum(bool(DELIMITERS.intersection(p)) for p in pieces)}
    grammar = Counter()
    stdlib = Counter()
    if language in {"baseline", "instar"}:
        edges, refs = instar_semantics(path, compiler)
        tokens = lex(source)
        grammar = grammar_choices(tokens)
        stdlib = stdlib_choices(tokens, refs)
    else:
        edges, rows["ast_nodes"] = external_source(source, language)
    rows["distances"] = [abs(bisect_right(ends, use) - bisect_right(ends, definition))
                         for definition, use in sorted(edges)]
    return rows, grammar, stdlib


def verify(program, sources, inputs, compiler):
    def execute(language, path):
        binary = path.with_name("program")
        if language == "Python":
            command = (sys.executable, path)
        elif language == "TypeScript":
            command = ("node", path)
        else:
            if language in {"instar", "baseline"}:
                run(compiler, "build", path, "--release", "-o", binary)
            elif language == "Rust":
                run("rustc", "--edition=2024", "-O", "-o", binary, path)
            elif language == "Go":
                run("go", "build", "-o", binary, path)
            command = (binary,)
        args = [inputs[program]] if program in inputs else []
        return run(*command, *args)

    expected = execute("Python", sources["Python"])
    for language, path in sources.items():
        if language != "Python":
            actual = execute(language, path)
            if actual != expected:
                raise SystemExit(f"{program}/{language}: expected {expected!r}, got {actual!r}")


def test_inputs(directory):
    ledger = directory / "ledger.txt"
    ledger.write_text("cash,15\ncash,-3\njar,7\njar,ten\nbad\n\ncash,1,2\n", encoding="utf8")
    words = directory / "words.txt"
    words.write_text("apple apple amber\tstone\nberry ash ash clay ice iris rose flame ink silk\n",
                     encoding="utf8")
    return {"ledger": ledger, "words": words}


def summary(row):
    distances = row["distances"]
    return {
        "tokens": row["tokens"],
        "delimiter_tokens": row["delimiter_tokens"],
        "delimiter_percent": 100 * row["delimiter_tokens"] / row["tokens"],
        "def_use_pairs": len(distances),
        "mean_def_use_tokens": mean(distances) if distances else None,
        "ast_nodes": row.get("ast_nodes"),
        "ast_nodes_per_token": row["ast_nodes"] / row["tokens"] if "ast_nodes" in row else None,
    }


def measure(programs, compiler, check):
    rows = []
    grammar = defaultdict(Counter)
    stdlib = defaultdict(Counter)
    totals = defaultdict(lambda: {"tokens": 0, "delimiter_tokens": 0, "distances": []})
    with tempfile.TemporaryDirectory(prefix="instar-token-density-") as scratch:
        directory = Path(scratch).resolve()
        inputs = test_inputs(directory)
        for program in programs:
            paths = {}
            for language, suffix in LANGUAGES.items():
                source = get_source(program, language)
                path = directory / program / language / f"{program}.{suffix}"
                path.parent.mkdir(parents=True)
                path.write_bytes(source)
                paths[language] = path
                row, syntax, library = source_metrics(source, path, language, compiler)
                rows.append({"program": program, "language": language, **summary(row)})
                grammar[language].update(syntax)
                stdlib[language].update(library)
                total = totals[language]
                total["tokens"] += row["tokens"]
                total["delimiter_tokens"] += row["delimiter_tokens"]
                total["distances"].extend(row["distances"])
                if "ast_nodes" in row:
                    total["ast_nodes"] = total.get("ast_nodes", 0) + row["ast_nodes"]
            if check:
                verify(program, paths, inputs, compiler)

    def entropy_summary(forms):
        return {"bits": entropy(forms), "variants": [
            {"family": family, "spelling": spelling, "count": count}
            for (family, spelling), count in sorted(forms.items())
        ]}

    return {
        "baseline": BASELINE,
        "tokenizer": "tiktoken 0.12.0 / cl100k_base",
        "verified_stdout": check,
        "rows": rows,
        "totals": {language: summary(row) for language, row in totals.items()},
        "reductions_percent": {language: 100 * (1 - totals["instar"]["tokens"] / totals[language]["tokens"])
                               for language in LANGUAGES if language != "instar"},
        "grammar_entropy": {language: entropy_summary(grammar[language])
                            for language in ("baseline", "instar")},
        "stdlib_synonym_entropy": {language: entropy_summary(stdlib[language])
                                   for language in ("baseline", "instar")},
    }


def number(value, decimals=2):
    return "-" if value is None else f"{value:.{decimals}f}"


def print_table(result):
    print(f'{result["tokenizer"]}, baseline {result["baseline"][:7]}')
    print("Program   Language      Tokens   Delimiter %   Def-use pairs   Mean distance   AST/token")
    for row in [*result["rows"], *({"program": "TOTAL", "language": lang, **r}
                                  for lang, r in result["totals"].items())]:
        print(f'{row["program"]:<9} {row["language"]:<12} {row["tokens"]:>6} '
              f'{number(row["delimiter_percent"]):>13} {row["def_use_pairs"]:>15} '
              f'{number(row["mean_def_use_tokens"]):>15} {number(row["ast_nodes_per_token"]):>11}')
    print("\nDense Instar token reduction")
    for language, reduction in result["reductions_percent"].items():
        print(f"  vs {language:<12} {reduction:6.2f}%")
    for key in ("grammar_entropy", "stdlib_synonym_entropy"):
        counts = ", ".join(f'{lang} {number(row["bits"], 3)}' for lang, row in result[key].items())
        print(f'{key.replace("_", " ")} (bits per occurrence): {counts}')
    if result["verified_stdout"]:
        print("PASS all six implementations of each selected program printed the same output")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", action="store_true", help="include exact counts and variant frequencies")
    parser.add_argument("--verify", action="store_true", help="build and compare stdout using Rust, Go and Node.js")
    parser.add_argument("--compiler", type=Path, default=ROOT / "instar")
    parser.add_argument("programs", nargs="*", metavar="PROGRAM", help=", ".join(PROGRAMS))
    args = parser.parse_args()
    programs = args.programs or PROGRAMS
    if set(programs) - set(PROGRAMS) or len(set(programs)) != len(programs):
        parser.error("select distinct workloads from: " + ", ".join(PROGRAMS))
    results = measure(programs, args.compiler.resolve(), args.verify)
    if args.json:
        print(json.dumps(results, indent=2))
    else:
        print_table(results)
    if args.verify and set(programs) == set(PROGRAMS):
        tokens = results["totals"]["instar"]["tokens"]
        limits = results["reductions_percent"]
        grammar = results["grammar_entropy"]["instar"]["bits"]
        if (tokens >= results["totals"]["Python"]["tokens"] or limits["baseline"] < 31
                or limits["Rust"] < 43 or grammar is None or grammar >= 0.15):
            raise SystemExit("Dense Instar missed the token or grammar entropy target")


if __name__ == "__main__":
    main()
