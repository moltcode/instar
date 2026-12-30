mod ast;
mod convert;
mod macros;

use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

use ast::*;
use convert::Converter;
use macros::CfgTarget;

struct Args {
    input: PathBuf,
    out: Option<PathBuf>,
    split_modules: Option<PathBuf>,
    max_chunk_bytes: usize,
    include_tests: bool,
    pretty: bool,
    expand: bool,
    cfg_os: Option<String>,
    cfg_arch: Option<String>,
}

fn parse_args() -> Result<Args, String> {
    let raw: Vec<String> = std::env::args().skip(1).collect();
    if raw.is_empty() || raw.iter().any(|a| a == "-h" || a == "--help") {
        return Err(
            "usage: rs2ins_ast <file.rs | crate_dir> [--out file.json] [--split-modules dir] [--include-tests] [--pretty] [--expand]"
                .to_string(),
        );
    }
    let mut input = None;
    let mut out = None;
    let mut split_modules = None;
    let mut max_chunk_bytes = 550_000usize;
    let mut include_tests = false;
    let mut pretty = false;
    let mut expand = false;
    let mut cfg_os = None;
    let mut cfg_arch = None;
    let mut i = 0;
    while i < raw.len() {
        match raw[i].as_str() {
            "--out" | "-o" => {
                i += 1;
                out = Some(PathBuf::from(raw.get(i).ok_or("missing path after --out")?));
            }
            "--split-modules" => {
                i += 1;
                split_modules = Some(PathBuf::from(
                    raw.get(i).ok_or("missing directory after --split-modules")?,
                ));
            }
            "--max-chunk-bytes" => {
                i += 1;
                max_chunk_bytes = raw
                    .get(i)
                    .ok_or("missing byte count after --max-chunk-bytes")?
                    .parse::<usize>()
                    .map_err(|_| "invalid integer for --max-chunk-bytes")?;
            }
            "--include-tests" => include_tests = true,
            "--pretty" => pretty = true,
            "--expand" => expand = true,
            "--cfg-os" => {
                i += 1;
                cfg_os = Some(raw.get(i).ok_or("missing value after --cfg-os")?.clone());
            }
            "--cfg-arch" => {
                i += 1;
                cfg_arch = Some(raw.get(i).ok_or("missing value after --cfg-arch")?.clone());
            }
            flag if flag.starts_with('-') => return Err(format!("unknown flag: {flag}")),
            path => {
                if input.is_some() {
                    return Err(format!("unexpected extra argument: {path}"));
                }
                input = Some(PathBuf::from(path));
            }
        }
        i += 1;
    }
    Ok(Args {
        input: input.ok_or("missing input file or crate directory")?,
        out,
        split_modules,
        max_chunk_bytes,
        include_tests,
        pretty,
        expand,
        cfg_os,
        cfg_arch,
    })
}

fn strip_toml_comment(line: &str) -> &str {
    let mut quote = None;
    let bytes = line.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        let b = bytes[i];
        if let Some(q) = quote {
            if b == b'\\' && q == b'"' && i + 1 < bytes.len() {
                i += 2;
                continue;
            }
            if b == q {
                quote = None;
            }
        } else if b == b'"' || b == b'\'' {
            quote = Some(b);
        } else if b == b'#' {
            return &line[..i];
        }
        i += 1;
    }
    line
}

fn toml_unquote(s: &str) -> String {
    let t = s.trim();
    if (t.starts_with('"') && t.ends_with('"') && t.len() >= 2)
        || (t.starts_with('\'') && t.ends_with('\'') && t.len() >= 2)
    {
        t[1..t.len() - 1].to_string()
    } else {
        t.to_string()
    }
}

fn toml_inline_field(body: &str, key: &str) -> Option<String> {
    let inner = body.trim().strip_prefix('{')?.strip_suffix('}')?;
    for part in inner.split(',') {
        let p = part.trim();
        if let Some((k, v)) = p.split_once('=') {
            if k.trim() == key {
                return Some(toml_unquote(v));
            }
        }
    }
    None
}

fn parse_dep_entry(name: &str, val: &str) -> CargoDepAst {
    let v = val.trim();
    if v.starts_with('{') {
        let path = toml_inline_field(v, "path");
        let version = toml_inline_field(v, "version");
        let optional = toml_inline_field(v, "optional").map(|s| s == "true").unwrap_or(false);
        let ws = toml_inline_field(v, "workspace").map(|s| s == "true").unwrap_or(false);
        let dep_kind = if path.is_some() {
            "path"
        } else if toml_inline_field(v, "git").is_some() {
            "git"
        } else if ws {
            "workspace"
        } else {
            "registry"
        };
        CargoDepAst {
            name: name.to_string(),
            dep_kind: dep_kind.to_string(),
            path,
            version,
            optional,
        }
    } else {
        CargoDepAst {
            name: name.to_string(),
            dep_kind: "registry".to_string(),
            path: None,
            version: Some(toml_unquote(v)),
            optional: false,
        }
    }
}

fn find_workspace_deps(start_dir: &Path) -> std::collections::BTreeMap<String, CargoDepAst> {
    let mut map = std::collections::BTreeMap::new();
    let mut cur = Some(start_dir);
    while let Some(d) = cur {
        let cargo = d.join("Cargo.toml");
        if let Ok(text) = fs::read_to_string(&cargo) {
            let mut section = String::new();
            for raw in text.lines() {
                let line = strip_toml_comment(raw).trim();
                if line.is_empty() {
                    continue;
                }
                if line.starts_with('[') && line.ends_with(']') {
                    section = line[1..line.len() - 1].trim().to_string();
                    continue;
                }
                if section == "workspace.dependencies" {
                    if let Some((k, v)) = line.split_once('=') {
                        let key = k.trim();
                        if !key.is_empty() {
                            let mut dep = parse_dep_entry(key, v);
                            if let Some(rel) = dep.path.clone() {
                                let abs = d.join(&rel);
                                dep.path = Some(
                                    fs::canonicalize(&abs)
                                        .unwrap_or(abs)
                                        .to_string_lossy()
                                        .to_string(),
                                );
                            }
                            map.insert(key.to_string(), dep);
                        }
                    }
                }
            }
            if !map.is_empty() {
                return map;
            }
        }
        cur = d.parent();
    }
    map
}

fn read_cargo_manifest(dir: &Path, include_tests: bool) -> (String, Vec<CargoDepAst>) {
    let mut crate_name = dir
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("crate")
        .to_string();
    let mut deps: Vec<CargoDepAst> = Vec::new();
    let cargo = dir.join("Cargo.toml");
    let Ok(text) = fs::read_to_string(&cargo) else {
        return (crate_name, deps);
    };
    let mut ws_deps: Option<std::collections::BTreeMap<String, CargoDepAst>> = None;
    let mut section = String::new();
    let mut seen_names = BTreeSet::new();
    for raw in text.lines() {
        let line = strip_toml_comment(raw).trim();
        if line.is_empty() {
            continue;
        }
        if line.starts_with('[') && line.ends_with(']') {
            section = line[1..line.len() - 1].trim().to_string();
            continue;
        }
        if section == "package" {
            if let Some((k, v)) = line.split_once('=') {
                if k.trim() == "name" {
                    let val = toml_unquote(v);
                    if !val.is_empty() {
                        crate_name = val;
                    }
                }
            }
            continue;
        }
        let is_dep_section = section == "dependencies"
            || (section.starts_with("target.") && section.ends_with(".dependencies"))
            || (include_tests && section == "dev-dependencies");
        if is_dep_section {
            if let Some((k, v)) = line.split_once('=') {
                let raw_key = k.trim();
                let dep_name = if let Some(base) = raw_key.strip_suffix(".workspace") {
                    base.trim()
                } else {
                    raw_key
                };
                if dep_name.is_empty() || !seen_names.insert(dep_name.to_string()) {
                    continue;
                }
                let mut dep = if raw_key.ends_with(".workspace") && v.trim() == "true" {
                    CargoDepAst {
                        name: dep_name.to_string(),
                        dep_kind: "workspace".to_string(),
                        path: None,
                        version: None,
                        optional: false,
                    }
                } else {
                    parse_dep_entry(dep_name, v)
                };
                if dep.dep_kind == "workspace" {
                    let ws = ws_deps.get_or_insert_with(|| find_workspace_deps(dir));
                    if let Some(resolved) = ws.get(dep_name) {
                        dep.dep_kind = resolved.dep_kind.clone();
                        dep.path = resolved.path.clone();
                        if dep.version.is_none() {
                            dep.version = resolved.version.clone();
                        }
                    }
                } else if let Some(rel) = dep.path.clone() {
                    let abs = dir.join(&rel);
                    dep.path = Some(
                        fs::canonicalize(&abs)
                            .unwrap_or(abs)
                            .to_string_lossy()
                            .to_string(),
                    );
                }
                deps.push(dep);
            }
        }
    }
    (crate_name, deps)
}

fn parse_file_module(
    mod_path: &str,
    file_path: &Path,
    rel_base: &Path,
    is_mod_rs: bool,
    target: &CfgTarget,
) -> (ModuleAst, usize, usize) {
    let rel = file_path
        .strip_prefix(rel_base)
        .unwrap_or(file_path)
        .to_string_lossy()
        .replace('\\', "/");
    let src = match fs::read_to_string(file_path) {
        Ok(s) => s,
        Err(err) => {
            return (
                ModuleAst {
                    path: mod_path.to_string(),
                    file: rel,
                    is_mod_rs,
                    parse_error: Some(format!("read error: {err}")),
                    ..Default::default()
                },
                0,
                0,
            );
        }
    };
    let parsed = match syn::parse_file(&src) {
        Ok(f) => f,
        Err(err) => {
            return (
                ModuleAst {
                    path: mod_path.to_string(),
                    file: rel,
                    is_mod_rs,
                    parse_error: Some(format!("parse error: {err}")),
                    ..Default::default()
                },
                0,
                0,
            );
        }
    };
    let mut conv = Converter::with_target(target.clone());
    let module = conv.convert_file(mod_path.to_string(), rel, is_mod_rs, &parsed);
    (module, conv.skipped_cfg_test, conv.macro_calls)
}

fn collect_crate_modules(
    root: &Path,
    mod_path: &str,
    file_path: &Path,
    is_mod_rs: bool,
    target: &CfgTarget,
    seen: &mut BTreeSet<PathBuf>,
    out: &mut Vec<ModuleAst>,
    skipped_tests: &mut usize,
    macro_calls: &mut usize,
) {
    let canon = fs::canonicalize(file_path).unwrap_or_else(|_| file_path.to_path_buf());
    if !seen.insert(canon) {
        return;
    }
    let (module, skipped, macros) = parse_file_module(mod_path, file_path, root, is_mod_rs, target);
    *skipped_tests += skipped;
    *macro_calls += macros;
    let submods = module.submods.clone();
    out.push(module);

    let parent_dir = file_path.parent().unwrap_or(root);
    let search_dir = if is_mod_rs || file_path.file_name().and_then(|s| s.to_str()) == Some("lib.rs")
        || file_path.file_name().and_then(|s| s.to_str()) == Some("main.rs")
    {
        parent_dir.to_path_buf()
    } else {
        let stem = file_path.file_stem().and_then(|s| s.to_str()).unwrap_or("");
        parent_dir.join(stem)
    };

    for sub in submods {
        let child_path = if mod_path.is_empty() || mod_path == "crate" {
            sub.clone()
        } else {
            format!("{mod_path}::{sub}")
        };
        let direct = search_dir.join(format!("{sub}.rs"));
        let nested = search_dir.join(&sub).join("mod.rs");
        if direct.is_file() {
            collect_crate_modules(root, &child_path, &direct, false, target, seen, out, skipped_tests, macro_calls);
        } else if nested.is_file() {
            collect_crate_modules(root, &child_path, &nested, true, target, seen, out, skipped_tests, macro_calls);
        }
    }
}

fn collect_loose_rs(dir: &Path, out: &mut Vec<PathBuf>) {
    let Ok(entries) = fs::read_dir(dir) else { return };
    let mut paths: Vec<PathBuf> = entries.filter_map(|e| e.ok().map(|e| e.path())).collect();
    paths.sort();
    for p in paths {
        if p.is_dir() {
            if p.file_name().and_then(|s| s.to_str()) == Some("target") {
                continue;
            }
            collect_loose_rs(&p, out);
        } else if p.extension().and_then(|s| s.to_str()) == Some("rs") {
            out.push(p);
        }
    }
}

fn count_items(items: &[ItemAst], stats: &mut AstStats) {
    for item in items {
        stats.item_count += 1;
        match item {
            ItemAst::Struct { serde, generics, .. } => {
                stats.struct_count += 1;
                if serde.is_some() {
                    stats.serde_type_count += 1;
                }
                if !generics.is_empty() {
                    stats.generic_item_count += 1;
                }
            }
            ItemAst::Enum { serde, generics, .. } => {
                stats.enum_count += 1;
                if serde.is_some() {
                    stats.serde_type_count += 1;
                }
                if !generics.is_empty() {
                    stats.generic_item_count += 1;
                }
            }
            ItemAst::Trait { generics, is_unsafe, .. } => {
                stats.trait_count += 1;
                if *is_unsafe {
                    stats.unsafe_count += 1;
                }
                if !generics.is_empty() {
                    stats.generic_item_count += 1;
                }
            }
            ItemAst::Impl { generics, is_unsafe, items, .. } => {
                stats.impl_count += 1;
                if *is_unsafe {
                    stats.unsafe_count += 1;
                }
                if !generics.is_empty() {
                    stats.generic_item_count += 1;
                }
                for ii in items {
                    if let ImplItemAst::Fn { sig, .. } = ii {
                        stats.fn_count += 1;
                        if sig.is_async {
                            stats.async_fn_count += 1;
                        }
                        if sig.is_unsafe {
                            stats.unsafe_count += 1;
                        }
                    }
                }
            }
            ItemAst::Fn { sig, .. } => {
                stats.fn_count += 1;
                if sig.is_async {
                    stats.async_fn_count += 1;
                }
                if sig.is_unsafe {
                    stats.unsafe_count += 1;
                }
                if !sig.generics.is_empty() {
                    stats.generic_item_count += 1;
                }
            }
            ItemAst::Const { .. } => stats.const_count += 1,
            ItemAst::TypeAlias { generics, .. } => {
                stats.type_alias_count += 1;
                if !generics.is_empty() {
                    stats.generic_item_count += 1;
                }
            }
            ItemAst::ExternBlock { .. } => stats.extern_block_count += 1,
            ItemAst::Mod { items: Some(inner), .. } => count_items(inner, stats),
            _ => {}
        }
    }
}

fn serialize_json<T: serde::Serialize>(val: &T, pretty: bool) -> Result<String, String> {
    if pretty {
        serde_json::to_string_pretty(val)
    } else {
        serde_json::to_string(val)
    }
    .map_err(|e| format!("json serialize error: {e}"))
}

fn main() {
    let args = match parse_args() {
        Ok(a) => a,
        Err(msg) => {
            eprintln!("{msg}");
            std::process::exit(if msg.starts_with("usage:") { 0 } else { 2 });
        }
    };

    if args.expand {
        eprintln!("note: stable rustc does not expose -Zunpretty=expanded; normalizing AST + derives/serde/std macros with syn");
    }

    let mut modules = Vec::new();
    let mut skipped_tests = 0usize;
    let mut macro_calls = 0usize;
    let crate_name;
    let mut crate_deps: Vec<CargoDepAst> = Vec::new();
    let root_str;

    let target = CfgTarget::new(
        args.cfg_os.unwrap_or_else(|| std::env::consts::OS.to_string()),
        args.cfg_arch.unwrap_or_else(|| std::env::consts::ARCH.to_string()),
        args.include_tests,
    );
    if args.input.is_file() {
        let parent = args.input.parent().unwrap_or_else(|| Path::new("."));
        crate_name = args
            .input
            .file_stem()
            .and_then(|s| s.to_str())
            .unwrap_or("module")
            .to_string();
        root_str = args.input.to_string_lossy().to_string();
        let (module, skipped, macros) =
            parse_file_module(&crate_name, &args.input, parent, false, &target);
        skipped_tests += skipped;
        macro_calls += macros;
        modules.push(module);
    } else if args.input.is_dir() {
        let (cname, cdeps) = read_cargo_manifest(&args.input, args.include_tests);
        crate_name = cname;
        crate_deps = cdeps;
        root_str = args.input.to_string_lossy().to_string();
        let lib_rs = args.input.join("src").join("lib.rs");
        let main_rs = args.input.join("src").join("main.rs");
        let mut seen = BTreeSet::new();
        if lib_rs.is_file() {
            collect_crate_modules(&args.input, "crate", &lib_rs, false, &target, &mut seen, &mut modules, &mut skipped_tests, &mut macro_calls);
        } else if main_rs.is_file() {
            collect_crate_modules(&args.input, "crate", &main_rs, false, &target, &mut seen, &mut modules, &mut skipped_tests, &mut macro_calls);
        } else {
            let mut loose = Vec::new();
            collect_loose_rs(&args.input, &mut loose);
            for p in loose {
                let mod_name = p
                    .strip_prefix(&args.input)
                    .unwrap_or(&p)
                    .with_extension("")
                    .to_string_lossy()
                    .replace(['/', '\\'], "::");
                let (m, sk, mc) = parse_file_module(&mod_name, &p, &args.input, false, &target);
                skipped_tests += sk;
                macro_calls += mc;
                modules.push(m);
            }
        }
    } else {
        eprintln!("error: input path does not exist: {}", args.input.display());
        std::process::exit(1);
    }

    let mut stats = AstStats {
        module_count: modules.len(),
        skipped_cfg_test_count: skipped_tests,
        macro_call_count: macro_calls,
        ..Default::default()
    };
    for m in &modules {
        if m.parse_error.is_some() {
            stats.parse_error_count += 1;
        }
        stats.unsafe_count += m.markers.unsafe_count;
        count_items(&m.items, &mut stats);
    }

    if let Some(split_dir) = &args.split_modules {
        if let Err(e) = fs::create_dir_all(split_dir) {
            eprintln!("error creating split dir {}: {e}", split_dir.display());
            std::process::exit(1);
        }
        let mut manifest_mods = Vec::new();
        for m in &modules {
            let slug = if m.path == "crate" {
                "lib".to_string()
            } else {
                m.path.replace("::", "__")
            };
            let full_json = match serialize_json(m, args.pretty) {
                Ok(j) => j,
                Err(e) => {
                    eprintln!("{e}");
                    std::process::exit(1);
                }
            };
            if full_json.len() <= args.max_chunk_bytes || m.items.len() <= 1 {
                let out_file = split_dir.join(format!("{slug}.json"));
                let size = full_json.len();
                if let Err(e) = fs::write(&out_file, full_json) {
                    eprintln!("error writing {}: {e}", out_file.display());
                    std::process::exit(1);
                }
                manifest_mods.push(serde_json::json!({
                    "path": m.path,
                    "file": m.file,
                    "json_file": format!("{slug}.json"),
                    "json_bytes": size,
                    "markers": m.markers,
                    "item_count": m.items.len(),
                    "parse_error": m.parse_error,
                }));
            } else {
                // Split large modules into item chunks under Instar std::json's 65,536-node cap.
                let mut chunks: Vec<Vec<ItemAst>> = Vec::new();
                let mut cur_chunk: Vec<ItemAst> = Vec::new();
                let mut cur_bytes = 0usize;
                for item in &m.items {
                    let item_len = serialize_json(item, false).map(|s| s.len()).unwrap_or(1024);
                    if !cur_chunk.is_empty() && cur_bytes + item_len > args.max_chunk_bytes {
                        chunks.push(cur_chunk);
                        cur_chunk = Vec::new();
                        cur_bytes = 0;
                    }
                    cur_bytes += item_len;
                    cur_chunk.push(item.clone());
                }
                if !cur_chunk.is_empty() {
                    chunks.push(cur_chunk);
                }
                let total_parts = chunks.len();
                for (ci, items) in chunks.into_iter().enumerate() {
                    let part_mod = ModuleAst {
                        path: format!("{}#part{}", m.path, ci),
                        file: m.file.clone(),
                        is_mod_rs: m.is_mod_rs,
                        docs: if ci == 0 { m.docs.clone() } else { Vec::new() },
                        attrs: if ci == 0 { m.attrs.clone() } else { Vec::new() },
                        uses: if ci == 0 { m.uses.clone() } else { Vec::new() },
                        submods: if ci == 0 { m.submods.clone() } else { Vec::new() },
                        items,
                        markers: m.markers.clone(),
                        parse_error: m.parse_error.clone(),
                    };
                    let part_json = match serialize_json(&part_mod, args.pretty) {
                        Ok(j) => j,
                        Err(e) => {
                            eprintln!("{e}");
                            std::process::exit(1);
                        }
                    };
                    let fname = format!("{slug}__part{ci:02}.json");
                    let out_file = split_dir.join(&fname);
                    let size = part_json.len();
                    if let Err(e) = fs::write(&out_file, part_json) {
                        eprintln!("error writing {}: {e}", out_file.display());
                        std::process::exit(1);
                    }
                    manifest_mods.push(serde_json::json!({
                        "path": part_mod.path,
                        "base_path": m.path,
                        "part": ci,
                        "parts": total_parts,
                        "file": m.file,
                        "json_file": fname,
                        "json_bytes": size,
                        "markers": m.markers,
                        "item_count": part_mod.items.len(),
                        "parse_error": m.parse_error,
                    }));
                }
            }
        }
        let manifest = serde_json::json!({
            "schema_version": 3,
            "name": crate_name,
            "root": root_str,
            "deps": crate_deps,
            "stats": stats,
            "modules": manifest_mods,
        });
        let manifest_path = split_dir.join("manifest.json");
        let mj = serialize_json(&manifest, true).unwrap();
        if let Err(e) = fs::write(&manifest_path, mj) {
            eprintln!("error writing {}: {e}", manifest_path.display());
            std::process::exit(1);
        }
        return;
    }

    let crate_ast = CrateAst {
        schema_version: 3,
        name: crate_name,
        root: root_str,
        is_macro_expanded: false,
        deps: crate_deps,
        modules,
        stats,
    };
    let json = match serialize_json(&crate_ast, args.pretty) {
        Ok(j) => j,
        Err(e) => {
            eprintln!("{e}");
            std::process::exit(1);
        }
    };
    if let Some(out_path) = &args.out {
        if let Some(parent) = out_path.parent() {
            if !parent.as_os_str().is_empty() {
                let _ = fs::create_dir_all(parent);
            }
        }
        if let Err(e) = fs::write(out_path, json) {
            eprintln!("error writing {}: {e}", out_path.display());
            std::process::exit(1);
        }
    } else {
        println!("{json}");
    }
}
