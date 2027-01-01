# SPDX-License-Identifier: MIT
# Generic Elixir AST extractor for ex2ins.
# Parses an .ex/.exs file with Code.string_to_quoted!/2 (no compilation needed)
# and prints normalized JSON AST to stdout (or --out PATH).

defmodule Ex2InsAst do
  def main(args) do
    :ok = :io.setopts(:standard_io, encoding: :unicode)
    {out_path, files} = parse_args(args, nil, [])

    case files do
      ["--dir", dir] ->
        roots = Enum.map(app_paths(dir), &extract_file/1)
        write_json(%{"schema" => "ex2ins-app/v2", "files" => roots}, out_path)

      ["--dir-stream", dir | dirs] ->
        write_app_stream(Enum.flat_map([dir | dirs], &app_paths/1), out_path)

      [path] ->
        write_json(extract_file(path), out_path)


      _ ->
        IO.puts(:stderr, "usage: elixir ex2ins_ast.exs [--out PATH] FILE.ex | --dir APP | --dir-stream APP [APP...]")
        System.halt(2)
    end
  end

  defp app_paths(dir) do
    paths = dir |> Path.join("lib/**/*.ex") |> Path.wildcard() |> Enum.sort()
    if paths == [], do: raise(ArgumentError, "no lib/**/*.ex source files in #{dir}")
    paths
  end

  defp write_app_stream(paths, nil), do: write_app_records(paths, :stdio)

  defp write_app_stream(paths, out_path) do
    File.open!(out_path, [:write, {:encoding, :utf8}], fn device -> write_app_records(paths, device) end)
  end

  defp write_app_records(paths, device) do
    IO.write(device, "ex2ins-app-stream/v1\n")
    Enum.each(paths, fn path -> IO.write(device, [encode_json(extract_file(path)), "\n"]) end)
  end

  defp extract_file(path), do: path |> File.read!() |> extract(path)

  defp write_json(root, out_path) do
    json = encode_json(root)
    if out_path, do: File.write!(out_path, json), else: IO.write(json)
  end

  defp parse_args(["--out", path | rest], _out, files), do: parse_args(rest, path, files)
  defp parse_args(["-o", path | rest], _out, files), do: parse_args(rest, path, files)
  defp parse_args([arg | rest], out, files), do: parse_args(rest, out, [arg | files])
  defp parse_args([], out, files), do: {out, Enum.reverse(files)}

  def extract(src, path) do
    lines = String.split(src, "\n")
    loc = length(lines)

    code_loc =
      Enum.count(lines, fn line ->
        t = String.trim(line)
        t != "" and not String.starts_with?(t, "#")
      end)

    ast = Code.string_to_quoted!(src, file: path, columns: true, token_metadata: false)
    modules = collect_modules(ast, path)

    %{
      "schema" => "ex2ins-ast/v2",
      "file" => path,
      "loc" => loc,
      "code_loc" => code_loc,
      "modules" => modules
    }
  end

  defp collect_modules({:__block__, _, exprs}, path) when is_list(exprs) do
    Enum.flat_map(exprs, &collect_modules(&1, path))
  end

  defp collect_modules({:defmodule, meta, [alias_ast, [do: body]]}, path) do
    [extract_module(alias_name(alias_ast), body, meta, path)]
  end

  defp collect_modules({:defmodule, meta, [alias_ast, body_kw]}, path) when is_list(body_kw) do
    body = Keyword.get(body_kw, :do, nil)
    [extract_module(alias_name(alias_ast), body, meta, path)]
  end

  defp collect_modules({:defprotocol, meta, [alias_ast, _]}, path) do
    [
      %{
        "name" => alias_name(alias_ast),
        "kind" => "protocol",
        "line" => line_of(meta),
        "file" => path,
        "unsupported" => ["defprotocol"]
      }
    ]
  end

  defp collect_modules({:defimpl, meta, [proto_ast | rest]}, path) do
    for_mod =
      case rest do
        [[for: mod_ast] | _] -> alias_name(mod_ast)
        _ -> "unknown"
      end

    [
      %{
        "name" => "#{alias_name(proto_ast)}.#{for_mod}",
        "kind" => "impl",
        "line" => line_of(meta),
        "file" => path,
        "unsupported" => ["defimpl"]
      }
    ]
  end

  defp collect_modules(_, _path), do: []

  defp extract_module(name, body, meta, path, inherited \\ %{}) do
    stmts =
      case body do
        {:__block__, _, xs} when is_list(xs) -> xs
        nil -> []
        single -> [single]
      end

    init = %{
      name: name,
      kind: "module",
      line: line_of(meta),
      file: path,
      aliases: Map.get(inherited, :aliases, []),
      imports: Map.get(inherited, :imports, []),
      requires: [],
      uses: [],
      behaviours: [],
      enforce_keys: [],
      structs: [],
      schema: nil,
      types: [],
      specs: %{},
      attrs: [],
      fn_clauses: [],
      macros: [],
      unsupported: [],
      nested_modules: [],
      pending_spec: nil,
      pending_enforce: []
    }

    state = Enum.reduce(stmts, init, &scan_stmt/2)

    functions = group_functions(Enum.reverse(state.fn_clauses), state.specs)

    %{
      "name" => state.name,
      "kind" => state.kind,
      "line" => state.line,
      "file" => state.file,
      "aliases" => Enum.reverse(state.aliases),
      "imports" => Enum.reverse(state.imports),
      "requires" => Enum.reverse(state.requires),
      "uses" => Enum.reverse(state.uses),
      "behaviours" => Enum.reverse(state.behaviours),
      "structs" => Enum.reverse(state.structs),
      "schema" => state.schema,
      "types" => Enum.reverse(state.types),
      "attrs" => Enum.reverse(state.attrs),
      "functions" => functions,
      "macros" => Enum.reverse(state.macros),
      "unsupported" => Enum.reverse(state.unsupported),
      "nested_modules" => Enum.reverse(state.nested_modules)
    }
  end

  defp scan_stmt({:alias, _, [target | opts]}, st) do
    full = alias_name(target)

    as_name =
      case opts do
        [[as: as_ast]] -> alias_name(as_ast)
        _ -> full |> String.split(".") |> List.last()
      end

    case target do
      {{:., _, [base, :{}]}, _, items} when is_list(items) ->
        base_str = alias_name(base)

        new_aliases =
          Enum.map(items, fn item ->
            leaf = alias_name(item)
            %{"full" => "#{base_str}.#{leaf}", "as" => leaf}
          end)

        %{st | aliases: Enum.reverse(new_aliases) ++ st.aliases}

      _ ->
        %{st | aliases: [%{"full" => full, "as" => as_name} | st.aliases]}
    end
  end

  defp scan_stmt({:import, _, [target | opts]}, st) do
    opts = List.first(opts, [])
    filter = fn option ->
      case Keyword.fetch(opts, option) do
        {:ok, entries} when is_list(entries) ->
          Enum.map(entries, fn {name, arity} -> "#{name}/#{arity}" end)
        _ ->
          nil
      end
    end
    entry = %{"module" => alias_name(target), "only" => filter.(:only), "except" => filter.(:except)}
    %{st | imports: [entry | st.imports]}
  end

  defp scan_stmt({:require, _, [target | _]}, st) do
    %{st | requires: [alias_name(target) | st.requires]}
  end

  defp scan_stmt({:use, meta, [target | opts]}, st) do
    entry = %{
      "module" => alias_name(target),
      "line" => line_of(meta),
      "opts" => Enum.map(opts, &enc_ast/1)
    }

    %{st | uses: [entry | st.uses]}
  end

  defp scan_stmt({:defstruct, meta, [fields]}, st) do
    parsed = parse_struct_fields(fields, st.pending_enforce)
    entry = %{"line" => line_of(meta), "fields" => parsed}
    %{st | structs: [entry | st.structs], pending_enforce: []}
  end

  defp scan_stmt({:schema, meta, [table, [do: body]]}, st) when is_binary(table) do
    fields = [%{"name" => "id", "required" => false, "default" => nil} | schema_fields(body)]
    entry = %{"line" => line_of(meta), "fields" => fields}
    %{st | structs: [entry | st.structs], schema: table}
  end

  defp scan_stmt({:defexception, meta, _}, st) do
    %{st | unsupported: [%{"kind" => "defexception", "line" => line_of(meta)} | st.unsupported]}
  end

  defp scan_stmt({:@, meta, [{:enforce_keys, _, [keys]}]}, st) when is_list(keys) do
    names = Enum.map(keys, &to_string/1)
    %{st | pending_enforce: names, enforce_keys: names ++ st.enforce_keys, attrs: [%{"name" => "enforce_keys", "line" => line_of(meta), "value" => enc_ast(keys)} | st.attrs]}
  end

  defp scan_stmt({:@, _, [{:behaviour, _, [mod_ast]}]}, st) do
    %{st | behaviours: [alias_name(mod_ast) | st.behaviours]}
  end

  defp scan_stmt({:@, _, [{:behavior, _, [mod_ast]}]}, st) do
    %{st | behaviours: [alias_name(mod_ast) | st.behaviours]}
  end

  defp scan_stmt({:@, _, [{:moduledoc, _, _}]}, st), do: st
  defp scan_stmt({:@, _, [{:doc, _, _}]}, st), do: st
  defp scan_stmt({:@, _, [{:impl, _, _}]}, st), do: st
  defp scan_stmt({:@, _, [{:callback, _, _}]}, st), do: st
  defp scan_stmt({:@, _, [{:optional_callbacks, _, _}]}, st), do: st
  defp scan_stmt({:@, _, [{:compile, _, _}]}, st), do: st
  defp scan_stmt({:@, _, [{:dialyzer, _, _}]}, st), do: st
  defp scan_stmt({:@, _, [{:deprecated, _, _}]}, st), do: st

  defp scan_stmt({:@, meta, [{kind, _, [type_expr]}]}, st) when kind in [:type, :typep, :opaque] do
    entry = parse_type_def(kind, type_expr, line_of(meta))
    %{st | types: [entry | st.types]}
  end

  defp scan_stmt({:@, meta, [{:spec, _, [spec_expr]}]}, st) do
    parsed = parse_spec(spec_expr, line_of(meta))

    case parsed do
      {key, spec_map} ->
        %{st | specs: Map.put(st.specs, key, spec_map)}

      nil ->
        st
    end
  end

  defp scan_stmt({:@, meta, [{attr_name, _, [val]}]}, st) when is_atom(attr_name) do
    entry = %{"name" => Atom.to_string(attr_name), "line" => line_of(meta), "value" => enc_ast(val)}
    %{st | attrs: [entry | st.attrs]}
  end

  defp scan_stmt({kind, meta, [head, body_kw]}, st) when kind in [:def, :defp] and is_list(body_kw) do
    body =
      if Enum.any?([:rescue, :catch, :after, :else], &Keyword.has_key?(body_kw, &1)) do
        {:try, meta, [body_kw]}
      else
        Keyword.get(body_kw, :do, nil)
      end

    clause = parse_clause(Atom.to_string(kind), head, body, line_of(meta))
    %{st | fn_clauses: [clause | st.fn_clauses]}
  end

  defp scan_stmt({kind, meta, [head]}, st) when kind in [:def, :defp] do
    clause = parse_clause(Atom.to_string(kind), head, :ex2ins_head_only, line_of(meta))
    %{st | fn_clauses: [clause | st.fn_clauses]}
  end

  defp scan_stmt({kind, meta, [head | _]}, st) when kind in [:defmacro, :defmacrop] do
    {name, args, _guard} = split_head(head)
    entry = %{"name" => name, "arity" => length(args), "kind" => Atom.to_string(kind), "line" => line_of(meta)}
    %{st | macros: [entry | st.macros]}
  end

  defp scan_stmt({:defmodule, meta, [alias_ast, [do: body]]}, st) do
    nested = extract_module(st.name <> "." <> alias_name(alias_ast), body, meta, st.file, st)
    %{st | nested_modules: [nested | st.nested_modules]}
  end

  defp scan_stmt({:defprotocol, meta, _}, st) do
    %{st | unsupported: [%{"kind" => "defprotocol", "line" => line_of(meta)} | st.unsupported]}
  end

  defp scan_stmt({:defimpl, meta, _}, st) do
    %{st | unsupported: [%{"kind" => "defimpl", "line" => line_of(meta)} | st.unsupported]}
  end

  defp scan_stmt(_other, st), do: st

  defp schema_fields({:__block__, _, fields}), do: Enum.flat_map(fields, &schema_fields/1)
  defp schema_fields({:field, _, [name, _type | rest]}) when is_atom(name) do
    opts = List.first(rest, [])
    [%{"name" => Atom.to_string(name), "required" => false, "default" => enc_ast(Keyword.get(opts, :default))}]
  end
  defp schema_fields({:timestamps, _, _}) do
    for name <- ["inserted_at", "updated_at"], do: %{"name" => name, "required" => false, "default" => nil}
  end
  defp schema_fields(_), do: []

  defp parse_struct_fields(fields, enforce) when is_list(fields) do
    Enum.map(fields, fn
      atom when is_atom(atom) ->
        name = Atom.to_string(atom)
        %{"name" => name, "required" => name in enforce, "default" => nil}

      {atom, default_ast} when is_atom(atom) ->
        name = Atom.to_string(atom)
        %{"name" => name, "required" => name in enforce, "default" => enc_ast(default_ast)}

      other ->
        %{"name" => inspect(other), "required" => false, "default" => nil}
    end)
  end

  defp parse_struct_fields(other, _enforce), do: [%{"name" => inspect(other), "required" => false, "default" => nil}]

  defp parse_type_def(kind, {:"::", _, [lhs, rhs]}, line) do
    name =
      case lhs do
        {n, _, _} when is_atom(n) -> Atom.to_string(n)
        _ -> "unknown"
      end

    %{
      "kind" => Atom.to_string(kind),
      "name" => name,
      "line" => line,
      "expr" => Macro.to_string(rhs)
    }
  end

  defp parse_type_def(kind, expr, line) do
    %{"kind" => Atom.to_string(kind), "name" => "unknown", "line" => line, "expr" => Macro.to_string(expr)}
  end

  defp parse_spec({:"::", _, [{name, _, args}, ret]}, line) when is_atom(name) do
    arg_list = if is_list(args), do: args, else: []
    arity = length(arg_list)

    {
      {Atom.to_string(name), arity},
      %{
        "args" => Enum.map(arg_list, &Macro.to_string/1),
        "ret" => Macro.to_string(ret),
        "line" => line
      }
    }
  end

  defp parse_spec({:when, _, [inner, _constraints]}, line), do: parse_spec(inner, line)
  defp parse_spec(_, _), do: nil

  defp parse_clause(vis, head, body, line) do
    {name, args, guard} = split_head(head)

    %{
      "visibility" => vis,
      "name" => name,
      "arity" => length(args),
      "line" => line,
      "args" => Enum.map(args, &enc_ast/1),
      "guard" => if(guard, do: enc_ast(guard), else: nil),
      "body" => if(body == :ex2ins_head_only, do: nil, else: enc_ast(body))
    }
  end

  defp split_head({:when, _, [inner, guard]}) do
    {name, args, _} = split_head(inner)
    {name, args, guard}
  end

  defp split_head({name, _, args}) when is_atom(name) do
    {Atom.to_string(name), if(is_list(args), do: args, else: []), nil}
  end

  defp split_head(other), do: {inspect(other), [], nil}

  defp group_functions(clauses, specs) do
    Enum.reduce(clauses, {[], %{}}, fn clause, {order, by_key} ->
      key = {clause["name"], clause["arity"]}

      if Map.has_key?(by_key, key) do
        {order, Map.update!(by_key, key, fn xs -> xs ++ [clause] end)}
      else
        {order ++ [key], Map.put(by_key, key, [clause])}
      end
    end)
    |> then(fn {order, by_key} ->
      Enum.map(order, fn {name, arity} = key ->
        cs = Map.fetch!(by_key, key)
        first = hd(cs)

        %{
          "name" => name,
          "arity" => arity,
          "visibility" => first["visibility"],
          "line" => first["line"],
          "spec" => Map.get(specs, key),
          "clauses" => cs
        }
      end)
    end)
  end

  defp enc_ast(nil), do: %{"k" => "nil"}
  defp enc_ast(b) when is_boolean(b), do: %{"k" => "bool", "v" => b}
  defp enc_ast(i) when is_integer(i), do: %{"k" => "int", "v" => i}
  defp enc_ast(f) when is_float(f), do: %{"k" => "float", "v" => f}
  defp enc_ast(s) when is_binary(s), do: %{"k" => "str", "v" => s}
  defp enc_ast(a) when is_atom(a), do: %{"k" => "atom", "v" => Atom.to_string(a)}

  defp enc_ast({a, b}) do
    %{"k" => "tuple", "items" => [enc_ast(a), enc_ast(b)]}
  end

  defp enc_ast({:{}, _, items}) when is_list(items) do
    %{"k" => "tuple", "items" => Enum.map(items, &enc_ast/1)}
  end

  defp enc_ast(list) when is_list(list) do
    if Keyword.keyword?(list) and list != [] do
      %{
        "k" => "kw",
        "pairs" => Enum.map(list, fn {k, v} -> %{"k" => Atom.to_string(k), "v" => enc_ast(v)} end)
      }
    else
      %{"k" => "list", "items" => Enum.map(list, &enc_ast/1)}
    end
  end

  defp enc_ast({:&, _, [position]}) when is_integer(position) do
    %{"k" => "var", "name" => "&#{position}"}
  end

  defp enc_ast({:|, _, [head, tail]}) do
    %{"k" => "cons", "head" => enc_ast(head), "tail" => enc_ast(tail)}
  end

  defp enc_ast({:%{}, _, pairs}) when is_list(pairs) do
    %{
      "k" => "map",
      "pairs" => Enum.map(pairs, fn
        {:|, _, [base, updates]} ->
          %{"update_base" => enc_ast(base), "updates" => enc_pairs(updates)}

        {k, v} ->
          %{"key" => enc_ast(k), "val" => enc_ast(v)}
      end)
    }
  end

  defp enc_ast({:%, _, [mod_ast, {:%{}, _, pairs}]}) do
    %{
      "k" => "struct",
      "mod" => alias_name(mod_ast),
      "pairs" => enc_pairs(pairs)
    }
  end

  defp enc_ast({:__aliases__, _, parts}) when is_list(parts) do
    %{"k" => "mod", "name" => Enum.map_join(parts, ".", &part_name/1)}
  end

  defp enc_ast({:__MODULE__, _, _}), do: %{"k" => "mod", "name" => "__MODULE__"}

  defp enc_ast({:__block__, _, exprs}) when is_list(exprs) do
    %{"k" => "block", "exprs" => Enum.map(exprs, &enc_ast/1)}
  end

  defp enc_ast({:@, _, [{name, _, ctx}]}) when is_atom(name) and (is_atom(ctx) or is_nil(ctx)) do
    %{"k" => "attr", "name" => Atom.to_string(name)}
  end

  defp enc_ast({:|>, _, [subj, {:case, meta, [kw]}]}) when is_list(kw) do
    enc_ast({:case, meta, [subj, kw]})
  end

  defp enc_ast({:|>, _, [lhs, rhs]}) do
    %{"k" => "pipe", "lhs" => enc_ast(lhs), "rhs" => enc_ast(rhs)}
  end

  defp enc_ast({:=, _, [lhs, rhs]}) do
    %{"k" => "assign", "lhs" => enc_ast(lhs), "rhs" => enc_ast(rhs)}
  end

  defp enc_ast({:\\, _, [param, default_ast]}) do
    %{"k" => "default", "param" => enc_ast(param), "default" => enc_ast(default_ast)}
  end

  defp enc_ast({:when, _, [pat, guard]}) do
    %{"k" => "guarded", "pat" => enc_ast(pat), "guard" => enc_ast(guard)}
  end

  defp enc_ast({:<-, _, [pat, expr]}) do
    %{"k" => "bind", "pat" => enc_ast(pat), "expr" => enc_ast(expr)}
  end

  defp enc_ast({:->, _, [args, body]}) when is_list(args) do
    %{"k" => "clause", "args" => Enum.map(args, &enc_ast/1), "body" => enc_ast(body)}
  end

  defp enc_ast({:case, _, [subj, kw]}) when is_list(kw) do
    clauses = Keyword.get(kw, :do, [])
    %{"k" => "case", "subj" => enc_ast(subj), "clauses" => enc_clauses(clauses)}
  end

  defp enc_ast({:cond, _, [kw]}) when is_list(kw) do
    clauses = Keyword.get(kw, :do, [])
    %{"k" => "cond", "clauses" => enc_clauses(clauses)}
  end

  defp enc_ast({:with, _, args}) when is_list(args) do
    {kw_list, gens} = split_trailing_keywords(args)
    do_body = Keyword.get(kw_list, :do, nil)
    else_clauses = Keyword.get(kw_list, :else, [])

    %{
      "k" => "with",
      "gens" => Enum.map(gens, &enc_ast/1),
      "body" => enc_ast(do_body),
      "else" => enc_clauses(else_clauses)
    }
  end

  defp enc_ast({:for, _, args}) when is_list(args) do
    {kw_list, gens} = split_trailing_keywords(args)
    do_body = Keyword.get(kw_list, :do, nil)
    into_expr = Keyword.get(kw_list, :into, nil)
    reduce_expr = Keyword.get(kw_list, :reduce, nil)

    %{
      "k" => "for",
      "gens" => Enum.map(gens, &enc_ast/1),
      "body" => enc_ast(do_body),
      "into" => if(Keyword.has_key?(kw_list, :into), do: enc_ast(into_expr), else: nil),
      "reduce" => if(Keyword.has_key?(kw_list, :reduce), do: enc_ast(reduce_expr), else: nil),
      "reduce_clauses" => if(Keyword.has_key?(kw_list, :reduce), do: enc_clauses(do_body), else: []),
      "uniq" => if(Keyword.has_key?(kw_list, :uniq), do: enc_ast(Keyword.fetch!(kw_list, :uniq)), else: nil)
    }
  end

  defp enc_ast({kind, _, [cond_expr, kw]}) when kind in [:if, :unless] and is_list(kw) do
    %{
      "k" => Atom.to_string(kind),
      "cond" => enc_ast(cond_expr),
      "then" => enc_ast(Keyword.get(kw, :do, nil)),
      "else" => if(Keyword.has_key?(kw, :else), do: enc_ast(Keyword.get(kw, :else)), else: nil)
    }
  end

  defp enc_ast({:try, _, [kw]}) when is_list(kw) do
    %{
      "k" => "try",
      "body" => enc_ast(Keyword.get(kw, :do, nil)),
      "rescue" => enc_clauses(Keyword.get(kw, :rescue, [])),
      "catch" => enc_clauses(Keyword.get(kw, :catch, [])),
      "else" => enc_clauses(Keyword.get(kw, :else, [])),
      "after" => if(Keyword.has_key?(kw, :after), do: enc_ast(Keyword.get(kw, :after)), else: nil)
    }
  end

  defp enc_ast({:receive, _, [kw]}) when is_list(kw) do
    %{
      "k" => "receive",
      "clauses" => enc_clauses(Keyword.get(kw, :do, [])),
      "after" => enc_clauses(Keyword.get(kw, :after, []))
    }
  end

  defp enc_ast({:fn, _, clauses}) when is_list(clauses) do
    %{"k" => "fn", "clauses" => enc_clauses(clauses)}
  end

  defp enc_ast({:&, _, [{:/, _, [{name, _, context} = target, arity]}]})
       when is_atom(name) and is_atom(context) and is_integer(arity) do
    %{"k" => "capture_ref", "target" => enc_ast(target), "arity" => arity}
  end

  defp enc_ast({:&, _, [{:/, _, [{{:., _, [_, _]}, _, []} = target, arity]}]})
       when is_integer(arity) do
    %{"k" => "capture_ref", "target" => enc_ast(target), "arity" => arity}
  end

  defp enc_ast({:&, _, [body]}) do
    {_, arity} = Macro.prewalk(body, 0, fn
      {:&, _, [position]} = node, acc when is_integer(position) -> {node, max(acc, position)}
      node, acc -> {node, acc}
    end)
    %{"k" => "capture", "body" => enc_ast(body), "arity" => arity}
  end

  defp enc_ast({:<<>>, _, parts}) when is_list(parts) do
    unwrapped =
      Enum.map(parts, fn
        {:"::", _, [{{:., _, [Kernel, :to_string]}, _, [inner]}, {:binary, _, _}]} ->
          %{"k" => "interp", "expr" => enc_ast(inner)}

        {:"::", _, [inner, {:binary, _, _}]} ->
          %{"k" => "interp", "expr" => enc_ast(inner)}

        other ->
          enc_ast(other)
      end)

    %{"k" => "bin", "parts" => unwrapped}
  end

  defp enc_ast({sigil, _, [{:<<>>, _, [text]}, mods]} = literal)
       when sigil in [:sigil_w, :sigil_W] and is_binary(text) and mods in [[], ~c"s", ~c"a", ~c"c"] do
    literal |> Macro.expand_once(__ENV__) |> enc_ast()
  end

  defp enc_ast({:sigil_r, _, [{:<<>>, _, parts}, mods]}) do
    pat =
      Enum.map_join(parts, "", fn
        s when is_binary(s) -> s
        other -> Macro.to_string(other)
      end)

    %{"k" => "regex", "pattern" => pat, "mods" => List.to_string(mods)}
  end

  defp enc_ast({{:., _, [Access, :get]}, _, [map_ast, key_ast]}) do
    %{"k" => "rcall", "mod" => "Access", "target" => enc_ast(Access), "fun" => "get", "args" => [enc_ast(map_ast), enc_ast(key_ast)]}
  end

  defp enc_ast({{:., _, [target, fun]}, _, args}) when is_atom(fun) and is_list(args) do
    %{
      "k" => "rcall",
      "mod" => alias_name(target),
      "target" => enc_ast(target),
      "fun" => Atom.to_string(fun),
      "args" => Enum.map(args, &enc_ast/1)
    }
  end

  defp enc_ast({{:., _, [target]}, _, args}) when is_list(args) do
    %{
      "k" => "acall",
      "target" => enc_ast(target),
      "args" => Enum.map(args, &enc_ast/1)
    }
  end

  defp enc_ast({op, _, [lhs, rhs]})
       when op in [:+, :-, :*, :/, :**, :++, :--, :<>, :==, :!=, :===, :!==, :<, :<=, :>, :>=, :and, :or, :&&, :||, :in, :not_in, :.. ] do
    %{"k" => "binop", "op" => Atom.to_string(op), "lhs" => enc_ast(lhs), "rhs" => enc_ast(rhs)}
  end

  defp enc_ast({op, _, [arg]}) when op in [:not, :!, :-, :+] do
    %{"k" => "unop", "op" => Atom.to_string(op), "arg" => enc_ast(arg)}
  end

  defp enc_ast({:^, _, [inner]}) do
    %{"k" => "pin", "arg" => enc_ast(inner)}
  end

  defp enc_ast({name, _, ctx}) when is_atom(name) and (is_atom(ctx) or is_nil(ctx)) do
    %{"k" => "var", "name" => Atom.to_string(name)}
  end

  defp enc_ast({name, _, args}) when is_atom(name) and is_list(args) do
    %{"k" => "call", "fun" => Atom.to_string(name), "args" => Enum.map(args, &enc_ast/1)}
  end

  defp enc_ast(other) do
    %{"k" => "raw", "src" => Macro.to_string(other)}
  end

  defp enc_pairs(pairs) when is_list(pairs) do
    Enum.map(pairs, fn
      {:|, _, [base, updates]} -> %{"update_base" => enc_ast(base), "updates" => enc_pairs(updates)}
      {k, v} -> %{"key" => enc_ast(k), "val" => enc_ast(v)}
    end)
  end

  defp enc_clauses(clauses) when is_list(clauses) do
    Enum.map(clauses, fn
      {:->, _, [pats, body]} ->
        {clean_pats, guard} =
          case pats do
            [{:when, _, items}] when is_list(items) and length(items) >= 2 ->
              {Enum.drop(items, -1), List.last(items)}

            _ ->
              {pats, nil}
          end

        %{
          "pats" => Enum.map(clean_pats, &enc_ast/1),
          "guard" => if(guard, do: enc_ast(guard), else: nil),
          "body" => enc_ast(body)
        }

      other ->
        %{"pats" => [], "guard" => nil, "body" => enc_ast(other)}
    end)
  end

  defp enc_clauses(other), do: [%{"pats" => [], "guard" => nil, "body" => enc_ast(other)}]

  # A do/end block may be a separate keyword list from options such as into.
  defp split_trailing_keywords(args) do
    {options, positional} = args |> Enum.reverse() |> Enum.split_while(&Keyword.keyword?/1)
    {options |> Enum.reverse() |> Enum.concat(), Enum.reverse(positional)}
  end

  defp alias_name({:__aliases__, _, parts}) when is_list(parts) do
    Enum.map_join(parts, ".", &part_name/1)
  end

  defp alias_name({:__MODULE__, _, _}), do: "__MODULE__"
  defp alias_name(a) when is_atom(a), do: ":#{Atom.to_string(a)}"
  defp alias_name({name, _, ctx}) when is_atom(name) and (is_atom(ctx) or is_nil(ctx)), do: Atom.to_string(name)
  defp alias_name(other), do: Macro.to_string(other)

  defp part_name(a) when is_atom(a), do: Atom.to_string(a)
  defp part_name(other), do: Macro.to_string(other)

  defp line_of(meta) when is_list(meta), do: Keyword.get(meta, :line, 0)
  defp line_of(_), do: 0

  # Minimal dependency-free JSON encoder (works on any Elixir 1.12+ without Jason).
  def encode_json(nil), do: "null"
  def encode_json(true), do: "true"
  def encode_json(false), do: "false"
  def encode_json(n) when is_integer(n), do: Integer.to_string(n)
  def encode_json(f) when is_float(f), do: Float.to_string(f)

  def encode_json(s) when is_binary(s) do
    if String.valid?(s) do
      escaped =
        s
        |> String.replace("\\", "\\\\")
        |> String.replace("\"", "\\\"")
        |> String.replace("\n", "\\n")
        |> String.replace("\r", "\\r")
        |> String.replace("\t", "\\t")
        |> String.replace("\b", "\\b")
        |> String.replace("\f", "\\f")

      escaped =
        Regex.replace(~r/[\x00-\x1f]/u, escaped, fn ch ->
          <<b>> = ch
          "\\u" <> String.pad_leading(Integer.to_string(b, 16) |> String.downcase(), 4, "0")
        end)

      "\"" <> escaped <> "\""
    else
      encoded =
        s
        |> :binary.bin_to_list()
        |> Enum.map_join("", fn b ->
          cond do
            b == ?" -> "\\\""
            b == ?\\ -> "\\\\"
            b == ?\n -> "\\n"
            b == ?\r -> "\\r"
            b == ?\t -> "\\t"
            b >= 0x20 and b <= 0x7E -> <<b>>
            true -> "\\u" <> String.pad_leading(Integer.to_string(b, 16) |> String.downcase(), 4, "0")
          end
        end)

      "\"" <> encoded <> "\""
    end
  end

  def encode_json(a) when is_atom(a), do: encode_json(Atom.to_string(a))

  def encode_json(list) when is_list(list) do
    "[" <> Enum.map_join(list, ",", &encode_json/1) <> "]"
  end

  def encode_json(map) when is_map(map) do
    inner =
      map
      |> Enum.sort_by(fn {k, _} -> to_string(k) end)
      |> Enum.map_join(",", fn {k, v} -> encode_json(to_string(k)) <> ":" <> encode_json(v) end)

    "{" <> inner <> "}"
  end
end

Ex2InsAst.main(System.argv())
