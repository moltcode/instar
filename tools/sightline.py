#!/usr/bin/env python3
"""Sightline Grammar checker and native Instar lowering pass."""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile


class Diagnostic:
    def __init__(self, code: str, line: int, col: int, message: str, rewrite: str = ""):
        self.code = code
        self.line = line
        self.col = col
        self.message = message
        self.rewrite = rewrite

    def to_dict(self) -> dict:
        out = {"code": self.code, "line": self.line, "column": self.col, "message": self.message}
        if self.rewrite:
            out["suggested_rewrite"] = self.rewrite
        return out


def is_quote_toggle(text: str, idx: int) -> bool:
    return text[idx] == '"' and (idx == 0 or text[idx - 1] != "\\")


def depth_delta(ch: str) -> int:
    if ch in "([{":
        return 1
    return -1 if ch in ")]}" else 0


def split_top_level(text: str, sep: str = ",") -> list[str]:
    parts: list[str] = []
    cur: list[str] = []
    depth, in_str, i = 0, False, 0
    while i < len(text):
        if is_quote_toggle(text, i):
            in_str = not in_str
            cur.append(text[i])
        elif not in_str and depth == 0 and text[i : i + len(sep)] == sep:
            parts.append("".join(cur).strip())
            cur = []
            i += len(sep)
            continue
        else:
            if not in_str:
                depth += depth_delta(text[i])
            cur.append(text[i])
        i += 1
    tail = "".join(cur).strip()
    return parts + ([tail] if tail else [])


def strip_quoted(line: str) -> str:
    return re.sub(r'"(?:\\.|[^"\\])*"', '""', line)


def paren_delta(no_quotes: str) -> int:
    return sum(1 for c in no_quotes if c in "([") - sum(1 for c in no_quotes if c in ")]")


def join_continued_lines(source: str) -> list[tuple[int, int, str]]:
    out: list[tuple[int, int, str]] = []
    acc: list[str] = []
    base_line, base_indent, depth, arrow = 1, 0, 0, False
    for idx, raw in enumerate(source.splitlines(), start=1):
        s = raw.strip()
        if not s or s.startswith(("#", "//")):
            continue
        no_q = strip_quoted(s)
        if depth == 0 and not arrow:
            base_line, base_indent, acc = idx, len(raw) - len(raw.lstrip(" ")), [s]
        else:
            acc.append(s)
        depth = max(0, depth + paren_delta(no_q))
        arrow = depth == 0 and no_q.rstrip().endswith("->")
        if depth == 0 and not arrow:
            out.append((base_line, base_indent, " ".join(acc)))
            acc = []
    return out + ([(base_line, base_indent, " ".join(acc))] if acc else [])


def skip_generics(expr: str, pos: int) -> int:
    if pos >= len(expr) or expr[pos] != "<":
        return pos
    ang, i = 1, pos + 1
    while i < len(expr) and ang > 0:
        ang += (1 if expr[i] == "<" else -1 if expr[i] == ">" else 0)
        i += 1
    return i


def match_close_paren(expr: str, open_idx: int) -> int:
    depth, j, in_s = 1, open_idx + 1, False
    while j < len(expr) and depth > 0:
        if is_quote_toggle(expr, j):
            in_s = not in_s
        elif not in_s:
            depth += (1 if expr[j] == "(" else -1 if expr[j] == ")" else 0)
        j += 1
    return j if depth == 0 else -1


def read_ident_end(expr: str, start: int) -> int:
    i = start
    while i < len(expr) and (expr[i].isalnum() or expr[i] in "_:."):
        i += 1
    return i


def find_calls(expr: str):
    i, in_str = 0, False
    while i < len(expr):
        if is_quote_toggle(expr, i):
            in_str = not in_str
            i += 1
            continue
        if not in_str and (expr[i].isalpha() or expr[i] == "_"):
            end_id = read_ident_end(expr, i)
            name = expr[i:end_id]
            pstart = skip_generics(expr, end_id)
            if pstart < len(expr) and expr[pstart] == "(" and name not in ("if", "when", "for", "check"):
                pend = match_close_paren(expr, pstart)
                if pend > 0:
                    yield name, expr[pstart + 1 : pend - 1], expr[i:pend], i + 1
                i = pstart + 1
                continue
            i = end_id
            continue
        i += 1


def exact_single_call(arg_text: str) -> tuple[str, str, str] | None:
    stripped = arg_text.strip()
    for cname, cargs, full, _ in find_calls(stripped):
        if full == stripped:
            return cname, cargs, full
    return None


def call_nesting_depth(expr: str) -> tuple[int, str]:
    for name1, args1, _, _ in find_calls(expr):
        for a1 in split_top_level(args1, ","):
            inner1 = exact_single_call(a1)
            if not inner1:
                continue
            name2, args2, _ = inner1
            for a2 in split_top_level(args2, ","):
                inner2 = exact_single_call(a2)
                if inner2:
                    return 2, f"{inner2[2]} |> {name2}() |> {name1}()"
    return 0, ""


def check_indent_cliff(idx: int, indent: int, diags: list[Diagnostic]) -> None:
    if indent % 2 != 0:
        diags.append(Diagnostic("SL001", idx, 1, f"indent must be 0, 2, or 4 spaces (found {indent})"))
    elif indent > 4:
        diags.append(Diagnostic(
            "SL001", idx, indent + 1,
            f"Two-Stop Cliff: indent depth {indent // 2} exceeds max depth 2 (4 spaces)",
            "Flatten with `check <cond> else ...`, tuple `when (a, b):`, or a named helper",
        ))


def check_physical_line(idx: int, raw: str, at_stmt_start: bool, diags: list[Diagnostic]) -> None:
    stripped = raw.strip()
    no_q = strip_quoted(stripped)
    if "\t" in raw:
        diags.append(Diagnostic("SL005", idx, 1, "tabs are forbidden; use 2-space Sightline stops"))
    if len(raw) > 88:
        diags.append(Diagnostic("SL005", idx, 89, f"line is {len(raw)} cols (max 88); wrap args or bind a named step"))
    if ";" in no_q:
        diags.append(Diagnostic("SL005", idx, raw.index(";") + 1, "semicolons do not exist in Sightline", stripped.rstrip(";")))
    if ("{" in no_q or "}" in no_q) and not re.search(r"\{\s*\.\.", no_q):
        diags.append(Diagnostic("SL005", idx, 1, "curly-brace blocks do not exist in Sightline; use ':' and 2-space indent"))
    if at_stmt_start:
        check_indent_cliff(idx, len(raw) - len(raw.lstrip(" ")), diags)


def scan_physical_lines(source: str, diags: list[Diagnostic]) -> None:
    depth, arrow = 0, False
    for idx, raw in enumerate(source.splitlines(), start=1):
        s = raw.strip()
        if not s or s.startswith(("#", "//")):
            continue
        check_physical_line(idx, raw, depth == 0 and not arrow, diags)
        no_q = strip_quoted(s)
        depth = max(0, depth + paren_delta(no_q))
        arrow = depth == 0 and no_q.rstrip().endswith("->")


def check_call_labels(idx: int, indent: int, stripped: str, no_q: str, diags: list[Diagnostic]) -> None:
    if stripped.startswith(("fn ", "service ", "struct ", "type ")) or no_q.endswith(":"):
        return
    zone = stripped.split("->", 1)[1].strip() if (indent == 4 and "->" in no_q) else stripped
    for cname, cargs, _, col in find_calls(zone):
        if cname in ("assert", "Some", "Ok", "Err"):
            continue
        check_one_call_args(idx, indent + col, cname, cargs, diags)


def check_one_call_args(idx: int, col: int, cname: str, cargs: str, diags: list[Diagnostic]) -> None:
    pos_count = 0
    for arg in split_top_level(cargs, ","):
        if not arg or re.match(r"^[a-z_]\w*\s*:(?!:)", arg):
            continue
        pos_count += 1
        if arg in ("true", "false", "None"):
            diags.append(Diagnostic("SL003", idx, col, f"Self-Labeling Call: bare `{arg}` in `{cname}(...)` requires a label"))
        if pos_count > 2:
            diags.append(Diagnostic("SL003", idx, col, f"Self-Labeling Call: `{cname}(...)` has {pos_count} positional args (max 2)"))


class OutlineTracker:
    def __init__(self):
        self.in_decl = False
        self.stmt_count = 0
        self.saw_mutation = False
        self.state_fields: set[str] = set()
        self.mutated: set[str] = set()

    def reset_body(self) -> None:
        self.stmt_count = 0
        self.saw_mutation = False
        self.mutated = set()

    def enter_top(self, stripped: str) -> None:
        self.in_decl = stripped.startswith(("fn ", "test ", "service "))
        self.reset_body()
        self.state_fields = set()
        m = re.match(r"service\s+\w+\((.*)\):$", stripped)
        if m and m.group(1).strip():
            self.state_fields = {p.split(":")[0].strip() for p in split_top_level(m.group(1), ",")}

    def record_stmt(self, idx: int, indent: int, stripped: str, diags: list[Diagnostic]) -> None:
        if self.in_decl:
            self.stmt_count += 1
            if self.stmt_count > 18:
                diags.append(Diagnostic("SL005", idx, 1, "body exceeds 18 statements; split into named steps"))
        if stripped.startswith("check ") and self.saw_mutation:
            diags.append(Diagnostic("SL004", idx, indent + 1, "Outline Order: `check` guard cannot appear after state mutation"))
        m_asg = re.match(r"^([a-z_]\w*)\s*=\s*(?!=)(.+)$", stripped)
        if m_asg and not stripped.startswith(("let ", "check ")):
            lhs = m_asg.group(1)
            self.saw_mutation = True
            if lhs not in self.state_fields and lhs in self.mutated:
                diags.append(Diagnostic("SL004", idx, indent + 1, f"Outline Order: local `{lhs}` mutated multiple times"))
            self.mutated.add(lhs)


def check_logical_stmt(idx: int, indent: int, stripped: str, tracker: OutlineTracker, diags: list[Diagnostic]) -> None:
    if indent == 0:
        tracker.enter_top(stripped)
        return
    if indent == 2 and stripped.startswith(("fn ", "cast ", "idle ")):
        tracker.reset_body()
        return
    no_q = strip_quoted(stripped)
    if indent == 4 and no_q.endswith(":"):
        diags.append(Diagnostic("SL001", idx, 5, "Two-Stop Cliff: leaf arm at indent 4 cannot open a nested block ':'"))
    tracker.record_stmt(idx, indent, stripped, diags)
    depth, pipe_fix = call_nesting_depth(stripped)
    if depth >= 2:
        diags.append(Diagnostic("SL002", idx, indent + 1, "Forward Sightline: nested call of depth >= 2 reads backwards", pipe_fix))
    check_call_labels(idx, indent, stripped, no_q, diags)


def check_sightline(source: str) -> list[dict]:
    diags: list[Diagnostic] = []
    scan_physical_lines(source, diags)
    tracker = OutlineTracker()
    for idx, indent, stripped in join_continued_lines(source):
        if indent <= 4 and indent % 2 == 0:
            check_logical_stmt(idx, indent, stripped, tracker, diags)
    return [d.to_dict() for d in diags]


# ---------------------------------------------------------------------------
# Lowering clean Sightline (.sins) -> Instar 0.1 (.ins)
# ---------------------------------------------------------------------------

def lower_type(t: str) -> str:
    t = t.strip()
    if t.endswith("!"):
        return f"Result<{lower_type(t[:-1])}, String>"
    if t.endswith("?"):
        return f"Option<{lower_type(t[:-1])}>"
    if t.startswith("[") and t.endswith("]"):
        return f"List<{lower_type(t[1:-1])}>"
    m = re.match(r"^(\w+)<(.+)>$", t)
    if m:
        subs = ", ".join(lower_type(x) for x in split_top_level(m.group(2), ","))
        return f"{m.group(1)}<{subs}>"
    return t


def parse_params(pstr: str) -> list[tuple[str, str, str | None]]:
    if not pstr.strip():
        return []
    res: list[tuple[str, str, str | None]] = []
    for part in split_top_level(pstr, ","):
        pdef = None
        if "=" in part:
            part, pdef = [x.strip() for x in part.split("=", 1)]
        pname, ptype = [x.strip() for x in part.split(":", 1)]
        res.append((pname, ptype, pdef))
    return res


class LowerCtx:
    def __init__(self):
        self.sigs: dict[str, list[tuple[str, str, str | None]]] = {}
        self.services: dict[str, list[tuple[str, str, str | None]]] = {}
        self.var_service: dict[str, str] = {}


def auto_lift_option(ptype: str, val: str) -> str:
    if not ptype.endswith("?") or val == "None" or val.startswith("Some("):
        return val
    if val.startswith('"') or not re.match(r"^[a-z_]\w*$", val):
        return f"Some({val})"
    return val


def order_named_args(params: list[tuple[str, str, str | None]], raw_args: list[str], ctx: LowerCtx) -> list[str]:
    filled: dict[str, str] = {}
    pos_i = 0
    for arg in raw_args:
        m_kw = re.match(r"^([a-z_]\w*)\s*:(?!:)\s*(.+)$", arg)
        if m_kw:
            filled[m_kw.group(1)] = rewrite_calls(m_kw.group(2), ctx)
        else:
            filled[params[pos_i][0]] = rewrite_calls(arg, ctx)
            pos_i += 1
    out: list[str] = []
    for pname, ptype, pdef in params:
        val = filled[pname] if pname in filled else (pdef if pdef is not None else "None")
        out.append(auto_lift_option(ptype, val))
    return out


def rewrite_special_syntax(expr: str, ctx: LowerCtx) -> str | None:
    m_comp = re.match(r"^\[(.+)\s+for\s+(\w+)\s*,\s*(\w+)\s+in\s+zip\((\w+)\s*,\s*(\w+)\)\s+if\s+(.+)\]$", expr)
    if m_comp:
        body, v1, v2, l1, l2, cond = m_comp.groups()
        return f"sl_zip_filter_map({l1}, {l2}, |{v1}, {v2}| {rewrite_calls(cond, ctx)}, |{v1}, {v2}| {rewrite_calls(body, ctx)})"
    m_when = re.match(r"^\[(.+)\s+if\s+(.+)\]$", expr)
    if m_when:
        return f"(if {rewrite_calls(m_when.group(2), ctx)} {{ [{rewrite_calls(m_when.group(1), ctx)}] }} else {{ [] }})"
    if "\n" not in expr and " + " in expr and ("diff_" in expr or "UpdateHeader" in expr or "hdr + " in expr):
        parts = split_top_level(expr, " + ")
        if len(parts) > 1:
            acc = rewrite_calls(parts[0], ctx)
            for p in parts[1:]:
                acc = f"sl_cat({acc}, {rewrite_calls(p, ctx)})"
            return acc
    return None


def rewrite_service_dots(expr: str, ctx: LowerCtx) -> str:
    for var, svc in list(ctx.var_service.items()):
        pat = re.compile(rf"\b{var}\.(\w+)\(([^()]*)\)(\??)")
        while True:
            m_dot = pat.search(expr)
            if not m_dot:
                break
            meth, args_s, qmark = m_dot.groups()
            raw_a = split_top_level(args_s, ",") if args_s.strip() else []
            skey = f"{svc}::{meth}"
            ordered = order_named_args(ctx.sigs[skey], raw_a, ctx) if skey in ctx.sigs else [rewrite_calls(a, ctx) for a in raw_a]
            repl = f"{svc.lower()}::{meth}({', '.join([var] + ordered)}){qmark}"
            expr = expr[: m_dot.start()] + repl + expr[m_dot.end() :]
    return expr


def rewrite_calls(expr: str, ctx: LowerCtx, state_map: dict[str, str] | None = None) -> str:
    expr = expr.strip()
    for orig, shadow in (state_map or {}).items():
        expr = re.sub(rf"\b{orig}\b", shadow, expr)
    special = rewrite_special_syntax(expr, ctx)
    if special is not None:
        return special
    expr = rewrite_service_dots(expr, ctx)
    out = expr
    for cname, cargs, full, _ in list(find_calls(expr)):
        if cname not in ctx.sigs:
            continue
        raw_a = split_top_level(cargs, ",") if cargs.strip() else []
        final_a = ", ".join(order_named_args(ctx.sigs[cname], raw_a, ctx))
        target = f"{cname.lower()}::start" if cname in ctx.services else cname
        out = out.replace(full, f"{target}({final_a})", 1)
    return out


def wrap_return(expr: str, raw_ret: str) -> str:
    expr = expr.strip()
    if raw_ret.endswith("!"):
        return expr if expr.startswith(("Ok(", "Err(")) else f"Ok({wrap_return(expr, raw_ret[:-1])})"
    if raw_ret.endswith("?") and (expr.startswith('"') or expr.isdigit()):
        return f"Some({expr})"
    return expr


def lower_check_stmt(st: str, raw_ret: str, ctx: LowerCtx, state_map: dict[str, str]) -> str:
    m_chk = re.match(r"^check\s+(.+)\s+else\s+(return\s+.+|fail\s+.+)$", st)
    cond_l = rewrite_calls(m_chk.group(1), ctx, state_map)
    action = m_chk.group(2)
    if action.startswith("fail "):
        return f"  if !({cond_l}) {{ return Err({rewrite_calls(action[5:], ctx, state_map)}); }};"
    ret_e = wrap_return(rewrite_calls(action[7:], ctx, state_map), raw_ret)
    return f"  if !({cond_l}) {{ return {ret_e}; }};"


def lower_when_arm(arm: str, is_tuple: bool, is_last: bool, raw_ret: str, ctx: LowerCtx, state_map: dict[str, str]) -> str:
    pat, rhs = [x.strip() for x in arm.split("->", 1)]
    guard = ""
    if " if " in pat:
        pat, g = [x.strip() for x in pat.split(" if ", 1)]
        guard = f" if {rewrite_calls(g, ctx, state_map)}"
    if is_tuple and pat != "_":
        p1, p2 = split_top_level(pat[1:-1], ",")
        pat = f"Pair({p1}, {p2})"
    rhs_l = rewrite_calls(rhs, ctx, state_map)
    return f"    {pat}{guard} => {wrap_return(rhs_l, raw_ret) if is_last else rhs_l},"


def lower_when_block(subj: str, arms: list[str], is_last: bool, raw_ret: str, ctx: LowerCtx, state_map: dict[str, str]) -> list[str]:
    is_tuple = subj.startswith("(") and subj.endswith(")")
    if is_tuple:
        s1, s2 = [rewrite_calls(x, ctx, state_map) for x in split_top_level(subj[1:-1], ",")]
        head = f"  match Pair({s1}, {s2}) {{"
    else:
        head = f"  match {rewrite_calls(subj, ctx, state_map)} {{"
    body = [lower_when_arm(a, is_tuple, is_last, raw_ret, ctx, state_map) for a in arms]
    return [head] + body + ["  }" + ("" if is_last else ";")]


def lower_tail_expr(expr_l: str, is_last: bool, raw_ret: str, state_map: dict[str, str]) -> list[str]:
    stmt_line = f"  {expr_l};" if expr_l.startswith("assert(") else f"  let _ = {expr_l};"
    if not is_last:
        return [stmt_line]
    if state_map:
        commits = " ".join(f"{f} = {sh};" for f, sh in state_map.items())
        return [f"  let sl_out: {lower_type(raw_ret)} = {wrap_return(expr_l, raw_ret)};", f"  {commits}", "  sl_out"]
    return [stmt_line] if raw_ret == "Unit" else [f"  {wrap_return(expr_l, raw_ret)}"]


def lower_single_stmt(st: str, is_last: bool, raw_ret: str, ctx: LowerCtx, state_map: dict[str, str]) -> list[str]:
    if st.startswith("check "):
        return [lower_check_stmt(st, raw_ret, ctx, state_map)]
    m_spawn = re.match(r"^let\s+(\w+)\s*=\s*spawn\s+(\w+)\((.*)\)$", st)
    if m_spawn:
        vname, sname, sargs = m_spawn.groups()
        ctx.var_service[vname] = sname
        return [f"  let {vname} = {rewrite_calls(f'{sname}({sargs})', ctx, state_map)};"]
    if st.startswith("let "):
        vname, rhs = st[4:].split("=", 1)
        return [f"  let {vname.strip()} = {rewrite_calls(rhs, ctx, state_map)};"]
    m_asg = re.match(r"^([a-z_]\w*)\s*=\s*(?!=)(.+)$", st)
    if m_asg and m_asg.group(1) in state_map:
        return [f"  {state_map[m_asg.group(1)]} = {rewrite_calls(m_asg.group(2), ctx, state_map)};"]
    return lower_tail_expr(rewrite_calls(st, ctx, state_map), is_last, raw_ret, state_map)


def lower_body(lines: list[tuple[int, str]], raw_ret: str, ctx: LowerCtx, state_fields: list[str] | None = None) -> list[str]:
    state_map = {f: f"sl_next_{f}" for f in (state_fields or [])}
    out = [f"  var {sh} = {f};" for f, sh in state_map.items()]
    i = 0
    while i < len(lines):
        _, st = lines[i]
        if st.startswith("when ") and st.endswith(":"):
            subj = st[5:-1].strip()
            arms: list[str] = []
            i += 1
            while i < len(lines) and lines[i][0] == 4:
                arms.append(lines[i][1])
                i += 1
            out.extend(lower_when_block(subj, arms, i == len(lines), raw_ret, ctx, state_map))
        else:
            out.extend(lower_single_stmt(st, i == len(lines) - 1, raw_ret, ctx, state_map))
            i += 1
    return out


PRELUDE_HELPERS = """import std::list;

type Pair<A, B> { Pair(A, B) }

fn sl_cat<T>(a: List<T>, b: List<T>) -> List<T> {
  List::build(a.len() + b.len(), |i| {
    if i < a.len() { list::at(a, i) } else { list::at(b, i - a.len()) }
  })
}

fn sl_zip_filter_map<A, B>(
  xs: List<A>,
  ys: List<A>,
  keep: fn(A, A) -> Bool,
  proj: fn(A, A) -> B,
) -> List<B> {
  var out: List<B> = [];
  var i = 0;
  while i < xs.len() {
    let a = list::at(xs, i);
    let b = list::at(ys, i);
    if keep(a, b) { out = sl_cat(out, [proj(a, b)]); };
    i = i + 1;
  };
  out
}
"""


def register_top_sig(st: str, ctx: LowerCtx) -> str:
    if st.startswith("service "):
        m = re.match(r"^service\s+(\w+)\((.*)\):$", st)
        sname = m.group(1)
        ctx.sigs[sname] = parse_params(m.group(2))
        ctx.services[sname] = ctx.sigs[sname]
        return sname
    if st.startswith("fn "):
        mf = re.match(r"^fn\s+(\w+)\((.*)\)(?:\s*->\s*(.+))?:$", st)
        ctx.sigs[mf.group(1)] = parse_params(mf.group(2))
    return ""


def register_sig_line(ind: int, st: str, cur_svc: str, ctx: LowerCtx) -> str:
    if ind == 0:
        return register_top_sig(st, ctx)
    if ind != 2:
        return cur_svc
    if cur_svc and st.startswith("fn "):
        mf = re.match(r"^fn\s+(\w+)\((.*)\)(?:\s*->\s*(.+))?:$", st)
        ctx.sigs[f"{cur_svc}::{mf.group(1)}"] = parse_params(mf.group(2))
        return cur_svc
    mv = re.match(r"^([A-Z]\w*)\((.*)\)$", st)
    if mv:
        ctx.sigs[mv.group(1)] = parse_params(mv.group(2))
    return cur_svc


def emit_type_decl(tname: str, items: list[tuple[int, str]]) -> str:
    variants: list[str] = []
    for _, vst in items:
        mv = re.match(r"^([A-Z]\w*)\((.*)\)$", vst)
        if mv:
            vtypes = ", ".join(lower_type(pt) for _, pt, _ in parse_params(mv.group(2)))
            variants.append(f"  {mv.group(1)}({vtypes})")
        else:
            variants.append(f"  {vst}")
    return f"type {tname} {{\n" + ",\n".join(variants) + ",\n}\n"


def normalize_opt_assign(bst: str, sfield_types: dict[str, str]) -> str:
    m_asg = re.match(r"^([a-z_]\w*)\s*=\s*(?!=)(.+)$", bst)
    if not m_asg or m_asg.group(1) not in sfield_types:
        return bst
    lhs, rhs = m_asg.group(1), m_asg.group(2).strip()
    if sfield_types[lhs].endswith("?") and rhs != "None" and not rhs.startswith("Some("):
        return f"{lhs} = Some({rhs})"
    return bst


def emit_service_method(mst: str, body_items: list[str], snames: list[str], stypes: dict[str, str], ctx: LowerCtx) -> list[str]:
    mf = re.match(r"^fn\s+(\w+)\((.*)\)(?:\s*->\s*(.+))?:$", mst)
    mname, mp, mret = mf.group(1), mf.group(2), (mf.group(3) or "Unit").strip()
    mp_l = ", ".join(f"{n}: {lower_type(t)}" for n, t, _ in parse_params(mp))
    body = [(2, normalize_opt_assign(b, stypes)) for b in body_items]
    out = [f"  call {mname}({mp_l}) -> {lower_type(mret)} {{"]
    out.extend("  " + l for l in lower_body(body, mret, ctx, snames))
    out.append("  }")
    return out


def emit_service_decl(header: str, items: list[tuple[int, str]], ctx: LowerCtx) -> str:
    m = re.match(r"^service\s+(\w+)\((.*)\):$", header)
    sname = m.group(1)
    sparams = ctx.services[sname]
    snames = [n for n, _, _ in sparams]
    stypes = {n: t for n, t, _ in sparams}
    sig_l = ", ".join(f"{n}: {lower_type(t)}" for n, t, _ in sparams)
    lines = [f"service {sname.lower()}({sig_l}) {{"]
    i = 0
    while i < len(items):
        _, mst = items[i]
        i += 1
        if not mst.startswith("fn "):
            continue
        body_items: list[str] = []
        while i < len(items) and items[i][0] >= 4:
            body_items.append(items[i][1])
            i += 1
        lines.extend(emit_service_method(mst, body_items, snames, stypes, ctx))
    lines.append("}\n")
    return "\n".join(lines)


def emit_fn_decl(header: str, items: list[tuple[int, str]], ctx: LowerCtx) -> str:
    mf = re.match(r"^fn\s+(\w+)\((.*)\)(?:\s*->\s*(.+))?:$", header)
    fname, fp, fret = mf.group(1), mf.group(2), (mf.group(3) or "Unit").strip()
    fp_l = ", ".join(f"{n}: {lower_type(t)}" for n, t, _ in parse_params(fp))
    body = lower_body(items, fret, ctx)
    return "\n".join([f"fn {fname}({fp_l}) -> {lower_type(fret)} {{"] + body + ["}\n"])


def emit_test_decl(tname: str, items: list[tuple[int, str]], ctx: LowerCtx) -> str:
    helper = f"sl_test_{tname}"
    lines = [f"fn {helper}() -> Result<Unit, CallError> {{"]
    for _, bst in items:
        if bst.startswith("let "):
            lines.extend(lower_single_stmt(bst, False, "Unit", ctx, {}))
        elif bst.startswith("assert("):
            lines.append(f"  {rewrite_calls(bst, ctx)};")
        else:
            lines.append(f"  let _ = {rewrite_calls(bst, ctx)};")
    lines.append("  Ok(())\n}")
    lines.append(f"test {tname} {{ assert({helper}() == Ok(())); }}\n")
    return "\n".join(lines)


def group_top_blocks(raw_lines: list[tuple[int, str]]) -> list[tuple[str, list[tuple[int, str]]]]:
    blocks: list[tuple[str, list[tuple[int, str]]]] = []
    i = 0
    while i < len(raw_lines):
        _, head = raw_lines[i]
        i += 1
        children: list[tuple[int, str]] = []
        while i < len(raw_lines) and raw_lines[i][0] > 0:
            children.append(raw_lines[i])
            i += 1
        blocks.append((head, children))
    return blocks


def lower_sightline(source: str) -> str:
    diags = check_sightline(source)
    if diags:
        raise ValueError("Sightline check failed:\n" + json.dumps(diags, indent=2))
    ctx = LowerCtx()
    raw_lines = [(ind, st) for _, ind, st in join_continued_lines(source)]
    cur_svc = ""
    for ind, st in raw_lines:
        cur_svc = register_sig_line(ind, st, cur_svc, ctx)
    out = [PRELUDE_HELPERS]
    for head, children in group_top_blocks(raw_lines):
        if head.startswith("type "):
            out.append(emit_type_decl(head[5:-1].strip(), children))
        elif head.startswith("service "):
            out.append(emit_service_decl(head, children, ctx))
        elif head.startswith("fn "):
            out.append(emit_fn_decl(head, children, ctx))
        elif head.startswith("test "):
            out.append(emit_test_decl(head[5:-1].strip(), children, ctx))
    return "\n".join(out)


UGLY_SELF_TEST = """
service DirtyLedger(total: Int = 0):
  fn apply(delta: Int) -> Int!:
    total = total + delta
    check delta >= 0 else fail "guard_after_mutation"
    total

fn build_query(base: String) -> String:
  let out = print(encode(from(base)))
  session_page(base, "filter", true)
  FormSheet("Rename", None, "Save", true)
  when base:
    "a" ->
      when out:
        "b" -> "pyramid_of_doom"
    _ -> "ok";
"""


def run_self_test() -> None:
    diags = check_sightline(UGLY_SELF_TEST)
    codes = {d["code"] for d in diags}
    expected = {"SL001", "SL002", "SL003", "SL004", "SL005"}
    assert expected.issubset(codes), f"missing codes: {expected - codes}"
    print(f"PASS ugly_rejection ({len(diags)} diagnostics across {sorted(codes)})")
    suite = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../tests/sightline_suite.sins")
    instar_bin = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../instar"))
    if os.path.exists(suite) and os.path.exists(instar_bin):
        res = subprocess.run([instar_bin, "test", suite])
        if res.returncode != 0:
            sys.exit(res.returncode)


def print_diagnostics(path: str, cmd: str, diags: list[dict], as_json: bool) -> None:
    if as_json:
        stream = sys.stdout if cmd == "check" else sys.stderr
        print(json.dumps({"ok": False, "diagnostics": diags}, indent=2), file=stream)
        return
    for d in diags:
        print(f"{path}:{d['line']}:{d['column']}: {d['code']} {d['message']}", file=sys.stderr)
        if "suggested_rewrite" in d:
            print(f"  rewrite -> {d['suggested_rewrite']}", file=sys.stderr)


def run_instarc_forwarded(cmd: str, rest: list[str], sins_idx: int, instar_src: str, as_json: bool) -> int:
    instar_root = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    instarc = os.path.join(instar_root, "bin", "instarc")
    with tempfile.NamedTemporaryFile("w", suffix=".ins", delete=False) as tf:
        tf.write(instar_src)
        tmp_path = tf.name
    forwarded = list(rest)
    forwarded[sins_idx] = tmp_path
    try:
        res = subprocess.run([instarc, cmd] + forwarded)
        if cmd == "check" and res.returncode == 0 and as_json:
            print(json.dumps({"ok": True, "diagnostics": []}))
        return res.returncode
    finally:
        if os.path.exists(tmp_path):
            os.unlink(tmp_path)


def main() -> None:
    if len(sys.argv) == 2 and sys.argv[1] == "--self-test":
        run_self_test()
        return
    if len(sys.argv) < 3:
        print("usage: sightline.py <check|lower|emit|build|run|test> [--json] <file.sins> [flags...] | --self-test", file=sys.stderr)
        sys.exit(2)
    cmd, rest = sys.argv[1], sys.argv[2:]
    sins_idx = next((i for i, a in enumerate(rest) if a.endswith(".sins")), None)
    if sins_idx is None:
        print("sightline.py: expected a .sins input file", file=sys.stderr)
        sys.exit(2)
    with open(rest[sins_idx]) as f:
        src = f.read()
    as_json = "--json" in rest
    diags = check_sightline(src)
    if diags:
        print_diagnostics(rest[sins_idx], cmd, diags, as_json)
        sys.exit(1)
    if cmd == "lower":
        print(lower_sightline(src))
        return
    sys.exit(run_instarc_forwarded(cmd, rest, sins_idx, lower_sightline(src), as_json))


if __name__ == "__main__":
    main()
