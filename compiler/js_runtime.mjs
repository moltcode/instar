// Section headers list exported identifiers, then their runtime dependencies.
// @ NULL VUNIT
const NULL = null, VUNIT = null;
// @ lm_fail
function lm_fail(message) { throw new Error(message); }
// @ B_panic : lm_fail
const B_panic = lm_fail;
// @ vb
const vb = x => x;
// @ tag is_tag lm_part some none
class Sum {
  constructor(label, fields) { this.label = label; this.fields = fields; }
}
const tag = (label, n, fields) => new Sum(label, fields ?? []);
const is_tag = (value, label) => value instanceof Sum && value.label === label;
const lm_part = (value, index) => (value instanceof Sum ? value.fields : value)[index];
const some = value => tag("Some", 1, [value]), none = tag("None", 0, []);
// @ checked lm_int_add : lm_fail
function checked(value) {
  if (BigInt.asIntN(64, value) !== value) lm_fail("integer overflow");
  return value;
}
const lm_int_add = (a, b) => checked(a + b);
// @ lm_int_sub : checked
const lm_int_sub = (a, b) => checked(a - b);
// @ lm_int_mul : checked
const lm_int_mul = (a, b) => checked(a * b);
// @ lm_int_pow : checked lm_fail
function lm_int_pow(base, exponent) {
  if (exponent < 0n) lm_fail("negative integer exponent");
  let value = 1n;
  for (; exponent; ) {
    if (exponent & 1n) value = checked(value * base);
    exponent >>= 1n;
    if (exponent) base = checked(base * base);
  }
  return value;
}
// @ lm_int_divmod : checked lm_fail
function lm_int_divmod(a, b, remainder) {
  if (!b) lm_fail("division by zero");
  return remainder ? a % b : checked(a / b);
}
// @ lm_int_band lm_int_bor lm_int_bxor lm_int_bnot lm_int_shl lm_int_shr : lm_fail
const lm_int_band = (a, b) => a & b, lm_int_bor = (a, b) => a | b;
const lm_int_bxor = (a, b) => a ^ b, lm_int_bnot = a => ~a;
function shift(n) {
  if (n < 0n || n >= 64n) lm_fail("shift count out of range");
  return n;
}
const lm_int_shl = (a, b) => BigInt.asIntN(64, a << shift(b));
const lm_int_shr = (a, b) => a >> shift(b);
// @ B_Int_to_float B_Float_to_int B_Float_round : lm_fail checked
const B_Int_to_float = Number;
function B_Float_to_int(x) {
  if (!Number.isFinite(x)) lm_fail("Float out of Int range");
  return checked(BigInt(Math.trunc(x)));
}
const B_Float_round = x => B_Float_to_int(x < 0 ? -Math.round(-x) : Math.round(x));

// @ B_Duration_ms
const B_Duration_ms = ms => ms;
// @ B_bytes
const B_bytes = s => new TextEncoder().encode(s);
// @ size : B_bytes
const size = x => BigInt(typeof x === "string" ? B_bytes(x).length : x.length);
// @ B_utf8 : some none
function B_utf8(x) {
  try { return some(new TextDecoder("utf-8", {fatal:true, ignoreBOM:true}).decode(x)); }
  catch { return none; }
}
// @ B_slice : some none
const B_slice = (x, i, n) => i < 0n || n < 0n || i + n > x.length ? none
  : some(x.slice(Number(i), Number(i + n)));
// @ B_Bytes_get : some none
const B_Bytes_get = (x, i) => i < 0n || i >= x.length ? none : some(BigInt(x[i]));
// @ equal lm_same : tag
function lm_same(a, b) {
  if (a === b) return true;
  if (!a || !b || typeof a !== "object" || Object.getPrototypeOf(a) !== Object.getPrototypeOf(b)) return false;
  if (a instanceof Sum) return a.label === b.label && lm_same(a.fields, b.fields);
  if (a instanceof Map) return a.size === b.size && [...a].every(([k, v]) =>
    [...b].some(([l, w]) => lm_same(k, l) && lm_same(v, w)));
  const keys = Object.keys(a);
  return keys.length === Object.keys(b).length &&
    keys.every(k => Object.hasOwn(b, k) && lm_same(a[k], b[k]));
}
const equal = lm_same;
// @ compare : tag B_bytes
function compare(a, b) {
  if (a === b) return 0;
  // Match native nested ordering, where NaN sorts after every number.
  if (Number.isNaN(a) || Number.isNaN(b)) return Number(Number.isNaN(a)) - Number(Number.isNaN(b));
  if (typeof a === "string") return compare(B_bytes(a), B_bytes(b));
  if (a instanceof Sum) return compare(a.label, b.label) || compare(a.fields, b.fields);
  if (a && typeof a === "object") {
    const x = ArrayBuffer.isView(a) ? a : Object.values(a);
    const y = ArrayBuffer.isView(b) ? b : Object.values(b);
    for (let i = 0; i < Math.min(x.length, y.length); i++) {
      const order = compare(x[i], y[i]);
      if (order) return order;
    }
    return x.length - y.length;
  }
  return a < b ? -1 : a > b ? 1 : 0;
}
// @ op : lm_same compare lm_fail
function op(operator, a, b) {
  if (operator === "+") return Array.isArray(a) ? a.concat(b) : a + b;
  if (operator === "==") return lm_same(a, b);
  if (operator === "!=") return !lm_same(a, b);
  const n = compare(a, b);
  switch (operator) {
    case "<": return n < 0;
    case ">": return n > 0;
    case "<=": return n <= 0;
    case ">=": return n >= 0;
    default: return lm_fail("unknown operator");
  }
}
// @ closure invoke
const closure = (fn, n, env) => args => fn(env, args);
const invoke = (fn, n, args) => fn(args);
// @ sequence lm_tuple
const sequence = (n, items) => items, lm_tuple = sequence;
// @ lm_list_from
const lm_list_from = (xs, start) => xs.slice(start);
// @ lm_list_sized lm_list_put lm_list_trim : lm_fail
function lm_list_sized(n) {
  if (n > 4194304n) lm_fail("list too large");
  return new Array(Number(n > 0 ? n : 0));
}
const lm_list_put = (xs, i, x) => { xs[i] = x; };
const lm_list_trim = (xs, n) => { xs.length = Number(n); };
// @ at_index lm_list_at : lm_fail
function at_index(xs, i) {
  if (i < 0n || i >= xs.length) lm_fail("index out of bounds");
  return i;
}
const lm_list_at = (xs, i) => xs[at_index(xs, i)];
// @ lm_bytes_at : at_index
const lm_bytes_at = (xs, i) => BigInt(xs[at_index(xs, i)]);
// @ B_List_take
const B_List_take = (xs, n) => n <= 0n ? [] : xs.slice(0, Number(n));
// @ B_List_push
const B_List_push = (xs, x) => [...xs, x];
// @ B_List_get : some none
const B_List_get = (xs, i) => i < 0n || i >= xs.length ? none : some(xs[i]);
// @ B_List_build : lm_list_sized lm_fail
function B_List_build(n, fn) {
  if (n < 0n) lm_fail("list length out of bounds");
  return Array.from(lm_list_sized(n), (_, i) => fn([BigInt(i)]));
}
// @ B_List_contains : lm_same
const B_List_contains = (xs, x) => xs.some(y => lm_same(x, y));
// @ B_List_unique : B_List_contains
const B_List_unique = xs => xs.reduce((out, x) => { if (!B_List_contains(out,x)) out.push(x); return out; }, []);
// @ B_List_find B_List_any B_List_all B_List_filter : some none
function B_List_find(xs, test) {
  const i = xs.findIndex(x => test([x]));
  return i < 0 ? none : some(xs[i]);
}
const B_List_any = (xs, test) => xs.some(x => test([x]));
const B_List_all = (xs, test) => xs.every(x => test([x]));
const B_List_filter = (xs, test) => xs.filter(x => test([x]));
// @ lm_list_sort : compare
const lm_list_sort = (xs, keys) => xs.map((_, i) => i)
  .sort((i, j) => compare(keys[i], keys[j])).map(i => xs[i]);
// @ B_List_extreme : compare lm_fail
function B_List_extreme(xs, max) {
  if (!xs.length) lm_fail("expected a nonempty list");
  return xs.reduce((a, b) => (max ? compare(a, b) < 0 : compare(a, b) > 0) ? b : a);
}
// @ B_Map_new lm_map_len B_Map_get B_Map_contains B_insert B_remove mapKey : lm_same some none
const B_Map_new = () => new Map(), lm_map_len = m => BigInt(m.size);
function mapKey(m, key) {
  if (m.has(key)) return key;
  for (const k of m.keys()) if (lm_same(k, key)) return k;
  return key;
}
function B_Map_get(m, key) {
  const k = mapKey(m, key);
  return m.has(k) ? some(m.get(k)) : none;
}
const B_Map_contains = (m, k) => m.has(mapKey(m, k));
const B_insert = (m, k, v) => new Map(m).set(mapKey(m, k), v);
function B_remove(m, k) {
  const copy = new Map(m);
  copy.delete(mapKey(m, k));
  return copy;
}
// @ lm_map_pairs lm_map_pair_at
const lm_map_pairs = m => [...m];
const lm_map_pair_at = (pairs, i) => pairs[i];
// @ B_List_tally X_instar_list_tally : mapKey
function B_List_tally(xs) {
  const m = new Map();
  for (const x of xs) {
    const k = mapKey(m, x);
    m.set(k, (m.get(k) ?? 0n) + 1n);
  }
  return m;
}
const X_instar_list_tally = B_List_tally;
// @ B_Map_entries
const B_Map_entries = m => Array.from(m, ([key, value]) => ({ key, value }));
// @ X_instar_sys_map_keys X_instar_sys_map_values
const X_instar_sys_map_keys = m => [...m.keys()];
const X_instar_sys_map_values = m => [...m.values()];
// @ X_instar_list_flatten
const X_instar_list_flatten = xs => xs.flat();
// @ lm_text_starts lm_text_from B_starts_with B_ends_with
const lm_text_starts = (s, p) => s.startsWith(p), lm_text_from = (s, p) => s.slice(p.length);
const B_starts_with = lm_text_starts, B_ends_with = (s, p) => s.endsWith(p);
// @ B_String_contains
const B_String_contains = (s, p) => s.includes(p);
// @ B_String_find : some none size
function B_String_find(s, p) {
  const i = s.indexOf(p);
  return i < 0 ? none : some(size(s.slice(0, i)));
}
// @ B_join
const B_join = (xs, separator) => xs.join(separator);
// @ B_replace_all : lm_fail
const B_replace_all = (s, from, to) => from ? s.replaceAll(from, () => to) : lm_fail("empty search text");
// @ B_trim_space
const B_trim_space = s => s.replace(/^[\t\n\r ]+|[\t\n\r ]+$/g, "");
// @ B_ascii_lower
const B_ascii_lower = s => s.replace(/[A-Z]/g, c => c.toLowerCase());
// @ B_split_on : lm_fail
const B_split_on = (s, p) => p ? s.split(p) : lm_fail("empty separator");
// @ B_split_lines
const B_split_lines = s => s === "" ? [] : s.replace(/\r?\n$/, "").split(/\r?\n/);
// @ B_split_words : B_trim_space
const B_split_words = s => B_trim_space(s).match(/[^\t-\r ]+/g) ?? [];
// @ B_parse_decimal : some none
function B_parse_decimal(s) {
  if (!/^[+-]?\d+$/.test(s)) return none;
  const n = BigInt(s);
  return BigInt.asIntN(64, n) === n ? some(n) : none;
}
// @ X_instar_text_parse_float : some none
function X_instar_text_parse_float(s) {
  const n = Number(s);
  return /^[+-]?(?:\d+(?:\.\d*)?|\.\d+)(?:e[+-]?\d+)?$/i.test(s) &&
    Number.isFinite(n) ? some(n) : none;
}
// @ X_instar_text_upper X_instar_text_chars
const X_instar_text_upper = s => s.toUpperCase(), X_instar_text_chars = s => [...s];
// @ X_instar_text_reverse
const X_instar_text_reverse = s => [...s].reverse().join("");
// @ X_instar_text_slice : lm_fail
function X_instar_text_slice(s, i, n) {
  const chars = [...s];
  if (i < 0n || n < 0n || i + n > chars.length) lm_fail("text slice out of bounds");
  return chars.slice(Number(i), Number(i + n)).join("");
}
// @ X_instar_text_repeat : lm_fail size
function X_instar_text_repeat(s, n) {
  if (n < 0n || size(s) * n > 33554432n) lm_fail("text repetition out of bounds");
  return s ? s.repeat(Number(n)) : s;
}
// @ X_instar_text_pad_left : X_instar_text_repeat lm_fail size
function X_instar_text_pad_left(s, width, fill) {
  const n = width - BigInt([...s].length);
  if (n <= 0n) return s;
  const chars = [...fill];
  if (!chars.length || n + size(s) > 33554432n) lm_fail("text padding out of bounds");
  const whole = n / BigInt(chars.length);
  const tail = chars.slice(0, Number(n % BigInt(chars.length))).join("");
  if (whole * size(fill) + size(tail) + size(s) > 33554432n) lm_fail("padded text too large");
  return X_instar_text_repeat(fill, whole) + tail + s;
}
// @ X_instar_text_builder_new X_instar_text_builder_push
const X_instar_text_builder_new = () => [];
const X_instar_text_builder_push = (parts, s) => { parts.push(s); };
// @ X_instar_text_builder_push_line
const X_instar_text_builder_push_line = (parts, s) => { parts.push(s, "\n"); };
// @ X_instar_text_builder_push_int X_instar_text_builder_push_float
const X_instar_text_builder_push_int = (parts, n) => { parts.push(String(n)); };
const X_instar_text_builder_push_float = X_instar_text_builder_push_int;
// @ X_instar_text_builder_finish
const X_instar_text_builder_finish = parts => parts.join("");
// @ X_instar_text_builder_len : size
const X_instar_text_builder_len = parts => size(parts.join(""));
// @ X_instar_text_builder_clear
const X_instar_text_builder_clear = parts => { parts.length = 0; };
// @ B_Ref_new B_Ref_get B_Ref_set B_Ref_update : VUNIT invoke
const B_Ref_new = value => ({value});
const B_Ref_get = ref => ref.value;
const B_Ref_set = (ref, value) => { ref.value = value; return VUNIT; };
const B_Ref_update = (ref, update) => B_Ref_set(ref, invoke(update, 1, [ref.value]));
// @ lm_trait_evidence lm_trait_method
const lm_trait_evidence = table => table;
const lm_trait_method = (table, method) => table[method];
// @ lm_dyn_new lm_dyn_call : NULL
const lm_dyn_new = (value, table) => ({value, table});
const lm_dyn_call = (box, method, args) => {
  args[0] = box.value;
  return box.table[method](NULL, args);
};
// @ X_instar_vec_with_capacity X_instar_vec_from_list X_instar_vec_push X_instar_vec_pop X_instar_vec_get X_instar_vec_at X_instar_vec_set X_instar_vec_len X_instar_vec_truncate X_instar_vec_swap X_instar_vec_reverse X_instar_vec_extend X_instar_vec_to_list X_instar_vec_clone lm_vec_at lm_vec_to_list : at_index B_List_get lm_fail some none
function X_instar_vec_with_capacity(n) {
  if (n < 0n || n > 4194304n) lm_fail("vector capacity out of bounds");
  return [];
}
const X_instar_vec_from_list = xs => [...xs];
const X_instar_vec_push = (v, x) => { v.buf.push(x); };
const X_instar_vec_pop = v => v.buf.length ? some(v.buf.pop()) : none;
const X_instar_vec_get = (v, i) => B_List_get(v.buf, i);
function lm_vec_at(v, i) {
  if (i < 0n || i >= v.buf.length) lm_fail("vector index out of range");
  return v.buf[i];
}
const X_instar_vec_at = lm_vec_at;
const X_instar_vec_set = (v, i, x) => { v.buf[at_index(v.buf, i)] = x; };
const X_instar_vec_len = v => BigInt(v.buf.length);
function X_instar_vec_truncate(v, n) {
  if (n < 0n) lm_fail("vector length out of bounds");
  if (n < v.buf.length) v.buf.length = Number(n);
}
function X_instar_vec_swap(v, i, j) {
  const a = at_index(v.buf, i), b = at_index(v.buf, j);
  [v.buf[a], v.buf[b]] = [v.buf[b], v.buf[a]];
}
const X_instar_vec_reverse = v => { v.buf.reverse(); };
const X_instar_vec_extend = (v, xs) => { for (const x of xs) v.buf.push(x); };
const lm_vec_to_list = v => [...v.buf];
const X_instar_vec_to_list = lm_vec_to_list, X_instar_vec_clone = lm_vec_to_list;
// @ js_float_text
function js_float_text(x) {
  if (Object.is(x, -0)) return "-0";
  if (!Number.isFinite(x)) return Number.isNaN(x) ? "nan" : x < 0 ? "-inf" : "inf";
  return String(x);
}
// @ B_text B_print B_eprint : tag
const B_text = String;
function show(value) {
  if (value === null) return "()";
  if (value instanceof Sum) return value.fields.length
    ? value.label + "(" + value.fields.map(show).join(", ") + ")" : value.label;
  if (Array.isArray(value)) return "[" + value.map(show).join(", ") + "]";
  return String(value);
}
const B_print = x => { console.log(show(x)); return null; };
const B_eprint = x => { console.error(show(x)); return null; };
// @ J ok err : tag
const J = (label, ...fields) => tag(label, fields.length, fields);
const ok = x => J("Ok", x), err = x => J("Err", x);
// @ B_Json_decode : J ok err checked lm_fail size
function B_Json_decode(s) {
  if (size(s) > 4194304n) return err("JSON exceeds 4 MiB");
  const token = /[ \t\r\n]*("(?:[^"\\\x00-\x1f]|\\.)*"|-?(?:0|[1-9]\d*)(?:\.\d+)?(?:[eE][+-]?\d+)?|true|false|null|[{},:[\]])/y;
  let end = 0, nodes = 0, t;
  function next() {
    token.lastIndex = end;
    const m = token.exec(s);
    if (!m) { t = undefined; return; }
    end = token.lastIndex;
    t = m[1];
  }
  function string() {
    if (t?.[0] !== '"') lm_fail("expected JSON string");
    const text = JSON.parse(t);
    if (/[\uD800-\uDFFF]/u.test(text)) lm_fail("invalid Unicode in JSON string");
    next();
    return text;
  }
  function need(c) {
    if (t !== c) lm_fail("expected " + c);
    next();
  }
  function read(depth) {
    if (++nodes > 65536 || depth > 128) lm_fail("JSON depth or node limit exceeded");
    const x = t;
    if (x === "{" || x === "[") {
      const object = x === "{", close = object ? "}" : "]";
      const values = object ? new Map() : [];
      next();
      if (t !== close) for (;;) {
        if (object) {
          const key = string();
          if (values.has(key)) lm_fail("duplicate JSON key");
          need(":");
          values.set(key, read(depth + 1));
        } else values.push(read(depth + 1));
        if (t === close) break;
        need(",");
      }
      next();
      return J(object ? "Object" : "Array", values);
    }
    if (x?.[0] === '"') return J("Text", string());
    next();
    if (x === "null") return tag("Null", 0, []);
    if (x === "true" || x === "false") return J("Boolean", x === "true");
    if (!x || !/^-?\d/.test(x) || x.length > 127) lm_fail("invalid JSON number");
    if (!/[.eE]/.test(x)) return J("Integer", checked(BigInt(x)));
    const n = Number(x);
    if (!Number.isFinite(n)) lm_fail("invalid JSON decimal");
    return J("Decimal", n);
  }
  try {
    next();
    const value = read(0);
    if (t !== undefined || !/^[ \r\t\n]*$/.test(s.slice(end))) lm_fail("trailing JSON text");
    return ok(value);
  } catch (e) { return err(e.message); }
}
// @ B_Json_encode : lm_fail size
function B_Json_encode(value) {
  let nodes = 0;
  function write({label, fields: [x]}, depth) {
    if (++nodes > 65536 || depth > 128) lm_fail("JSON depth or node limit exceeded");
    switch (label) {
      case "Null": return "null";
      case "Text": return JSON.stringify(x);
      case "Integer": case "Boolean": return String(x);
      case "Decimal": {
        if (!Number.isFinite(x)) lm_fail("non-finite JSON number");
        const s = Object.is(x, -0) ? "-0" : String(x);
        return /[.eE]/.test(s) ? s : s + ".0";
      }
      case "Array": return "[" + x.map(v => write(v, depth + 1)).join(",") + "]";
      case "Object": return "{" + [...x].map(([k,v]) => JSON.stringify(k) + ":" + write(v, depth + 1)).join(",") + "}";
      default: return lm_fail("expected JSON value");
    }
  }
  const s = write(value, 0);
  if (size(s) > 4194304n) lm_fail("encoded JSON exceeds 4 MiB");
  return s;
}
// @ lm_json_read_as : B_Json_decode ok err project
function lm_json_read_as(input, schema, parse) {
  if (parse) {
    const result = B_Json_decode(input);
    if (result.label === "Err") return result;
    input = result.fields[0];
  }
  try { return ok(project(input, schema, true, false)); }
  catch (e) { return err(e.message); }
}
// @ lm_json_write_as : project
const lm_json_write_as = (input, schema, omit) => project(input, schema, false, omit);
// @ project : J some none lm_fail
const primitives = {Unit:"Null", Bool:"Boolean", Int:"Integer", Float:"Decimal", String:"Text"};
function project(input, schema, read, omit) {
  let nodes = 0;
  function visit(value, describe, depth) {
    if (++nodes > 65536 || depth > 128) lm_fail("JSON projection limit exceeded");
    const [kind, name, keys, refs] = describe();
    const label = value?.label, data = read ? value?.fields[0] : value;
    const child = (v, i = 0) => visit(v, refs[i], depth + 1);
    const expect = expected => { if (read && label !== expected) lm_fail("expected " + name); };
    const primitive = primitives[kind];
    if (primitive) {
      if (!read) return kind === "Unit" ? J(primitive) : J(primitive, data);
      if (kind === "Float" && label === "Integer") return Number(data);
      expect(primitive);
      return kind === "Unit" ? null : data;
    }
    switch (kind) {
      case "Json":
        if (value) return value;
        break;
      case "Option":
        if (read) return !value || label === "Null" ? none : some(child(value));
        return label === "None" ? J("Null") : child(value.fields[0]);
      case "List": case "Tuple":
        expect("Array");
        if (kind === "Tuple" && data.length !== refs.length) break;
        const items = data.map((v,i) => child(v, kind === "List" ? 0 : i));
        return read ? items : J("Array", items);
      case "Map":
        expect("Object");
        const map = new Map([...data].map(([k,v]) => [k,child(v)]));
        return read ? map : J("Object", map);
      case "struct":
        expect("Object");
        if (read) return Object.fromEntries(keys.map((k,i) => [k,child(data.get(k),i)]));
        return J("Object", new Map(keys.flatMap((k,i) =>
          omit && refs[i]()[0] === "Option" && data[k].label === "None" ? [] : [[k,child(data[k],i)]])));
      case "type": {
        expect("Object");
        const name = read ? data.get("tag") : value;
        if (read && name?.label !== "Text") break;
        const i = keys.indexOf(read ? name.fields[0] : label);
        if (i >= 0) return child(read ? data.get("fields") : value,i);
        break;
      }
      case "case": {
        expect("Array");
        const fields = read ? data : value.fields;
        if (fields.length !== refs.length) break;
        const parts = fields.map(child);
        return read ? tag(name, parts.length, parts)
          : J("Object", new Map([["tag",J("Text",name)],["fields",J("Array",parts)]]));
      }
    }
    lm_fail("expected " + name);
  }
  return visit(input, schema, 0);
}
// @ observer
let observer;
// @ observed : observer
function observed(run, invalidate) {
  const job = {
    depends: new Set(),
    invalidate,
    clear() {
      for (const source of job.depends) source.users.delete(job);
      job.depends.clear();
    },
    run() {
      job.clear();
      const parent = observer;
      observer = job;
      try { return run(); }
      finally { observer = parent; }
    }
  };
  return job;
}
// @ flush pending
let flushing = false;
const pending = new Set();
function flush() {
  if (flushing) return;
  flushing = true;
  try {
    for (const job of pending) {
      pending.delete(job);
      job.run();
    }
  } finally { flushing = false; }
}
// @ X_std_dom_signal notify X_std_dom_get : observer
const X_std_dom_signal = value => ({handle:{value, users:new Set()}});
function notify(source) {
  for (const job of [...source.users]) job.invalidate();
}
function X_std_dom_get({handle}) {
  if (observer) {
    observer.depends.add(handle);
    handle.users.add(observer);
  }
  handle.refresh?.();
  return handle.value;
}
// @ X_std_dom_set : notify flush lm_fail
function X_std_dom_set({handle}, next) {
  if (handle.refresh) lm_fail("cannot set a memo");
  if (Object.is(handle.value, next)) return null;
  handle.value = next;
  notify(handle);
  flush();
  return null;
}
// @ X_std_dom_update : X_std_dom_set
const X_std_dom_update = (s, f) => X_std_dom_set(s, f([s.handle.value]));
// @ domOwned
let domOwner;
function domOwned(cleanup) {
  const owner = domOwner;
  let live = true;
  const dispose = () => {
    if (live) {
      live = false;
      owner?.delete(dispose);
      cleanup();
    }
    return null;
  };
  owner?.add(dispose);
  return dispose;
}
// @ domDispose
const domDispose = scope => { for (const dispose of scope) dispose(); };
// @ domScope : domOwned domDispose
function domScope(scope, run) {
  const owner = domOwner;
  domOwner = scope;
  try { return run(); }
  catch (error) { domDispose(scope); throw error; }
  finally { domOwner = owner; }
}
// @ X_std_dom_effect : observed flush pending domOwned domScope domDispose
function X_std_dom_effect(f) {
  const scope = new Set();
  const job = observed(() => {
    domDispose(scope);
    return domScope(scope, () => f([]));
  }, () => pending.add(job));
  const dispose = domOwned(() => {
    pending.delete(job);
    job.clear();
    domDispose(scope);
  });
  job.invalidate();
  try { flush(); }
  catch (error) { dispose(); throw error; }
  return dispose;
}
// @ X_std_dom_memo : observed X_std_dom_signal notify domOwned
function X_std_dom_memo(f) {
  const s = X_std_dom_signal(), h = s.handle;
  let dirty = true;
  const job = observed(() => f([]), () => {
    if (!dirty) { dirty = true; notify(h); }
  });
  h.refresh = () => {
    if (dirty) { h.value = job.run(); dirty = false; }
  };
  domOwned(() => { job.clear(); h.refresh = () => {}; });
  return s;
}
// @ domBind domClean : domDispose
const domCleanup = new WeakMap();
function domBind(handle, dispose) {
  if (!domCleanup.has(handle)) domCleanup.set(handle, new Set());
  const scope = domCleanup.get(handle);
  scope.add(dispose);
  return () => { scope.delete(dispose); return dispose(); };
}
function domClean(handle) {
  const scope = domCleanup.get(handle);
  domCleanup.delete(handle);
  if (scope) domDispose(scope);
  for (let child = handle.firstChild; child; child = child.nextSibling) domClean(child);
}
// @ domFirst domLast domInsert
const domFirst = node => node.first ?? node.handle;
const domLast = node => node.last ?? node.handle;
function domInsert(parent, node, before) {
  const last = domLast(node);
  let child = domFirst(node);
  if (child.parentNode === parent && (child === before || last.nextSibling === before)) return;
  for (;;) {
    const next = child.nextSibling;
    if (parent.moveBefore && child.parentNode === parent) parent.moveBefore(child, before);
    else parent.insertBefore(child, before);
    if (child === last) break;
    child = next;
  }
}
// @ X_std_dom_mount : lm_fail domClean domInsert domLast
function X_std_dom_mount(selector, node) {
  const root = document.querySelector(selector);
  if (!root) lm_fail("mount target missing: " + selector);
  domInsert(root, node, root.firstChild);
  while (domLast(node).nextSibling) {
    const child = domLast(node).nextSibling;
    domClean(child);
    child.remove();
  }
  return null;
}
// @ domElement : domInsert
function domElement(handle, attrs, children) {
  for (const [key, value] of attrs) handle.setAttribute(key, value);
  for (const child of children) domInsert(handle, child, null);
  return {handle};
}
// @ X_std_dom_el : domElement
const X_std_dom_el = (name, attrs, children) => domElement(document.createElement(name), attrs, children);
// @ X_std_dom_svg : domElement
const X_std_dom_svg = (name, attrs, children) =>
  domElement(document.createElementNS("http://www.w3.org/2000/svg", name), attrs, children);
// @ X_std_dom_text
const X_std_dom_text = value => ({handle:document.createTextNode(value)});
// @ domListen : domOwned
function domListen(target, name, listener) {
  target.addEventListener(name, listener);
  return domOwned(() => target.removeEventListener(name, listener));
}
// @ X_std_dom_on : domBind domListen
function X_std_dom_on({handle}, name, f) {
  return domBind(handle, domListen(handle, name, event => f([{handle:event}])));
}
// @ X_std_dom_input_value
const X_std_dom_input_value = ({handle}) => String(handle.value ?? "");
// @ X_std_dom_set_title
const X_std_dom_set_title = title => { document.title = title; return null; };
// @ X_std_dom_reactive_text : X_std_dom_text X_std_dom_effect domBind
function X_std_dom_reactive_text(f) {
  const node = X_std_dom_text("");
  domBind(node.handle, X_std_dom_effect(() => { node.handle.data = f([]); }));
  return node;
}
// @ domRegion domRow domRemoveRow : observer domScope domDispose domFirst domLast domClean domBind domOwned X_std_dom_effect
function domRegion(run, cleanup) {
  const handle = document.createDocumentFragment();
  const first = document.createComment(""), last = document.createComment("");
  handle.append(first, last);
  const stop = X_std_dom_effect(() => run(first.parentNode, last));
  domBind(first, domOwned(() => { stop(); cleanup(); }));
  return {handle, first, last};
}
function domRow(render) {
  const scope = new Set();
  const parent = observer;
  observer = undefined;
  try { return {node:domScope(scope, render), scope}; }
  finally { observer = parent; }
}
function domRemoveRow({node, scope}) {
  domDispose(scope);
  let child = domFirst(node);
  const last = domLast(node);
  for (;;) {
    const next = child.nextSibling;
    domClean(child);
    child.remove();
    if (child === last) break;
    child = next;
  }
}
// @ X_std_dom_each : domRegion domRow domRemoveRow domFirst domInsert domDispose X_std_dom_get X_std_dom_signal X_std_dom_set mapKey lm_fail
function X_std_dom_each(items, key, render) {
  const find = (rows, id) => id && typeof id === "object" ? mapKey(rows, id) : id;
  let rows = new Map();
  return domRegion((parent, end) => {
    const values = new Map();
    for (const value of X_std_dom_get(items)) {
      const id = key([value]);
      if (values.has(find(values, id))) lm_fail("duplicate dom::each key");
      values.set(find(rows, id), value);
    }
    const next = new Map();
    try {
      for (const [id, value] of values) {
        let row = rows.get(id);
        if (!row) {
          const item = X_std_dom_signal(value);
          row = {...domRow(() => render([item])), item};
        }
        next.set(id, row);
      }
    } catch (error) {
      for (const [id, row] of next) if (!rows.has(id)) domRemoveRow(row);
      throw error;
    }
    for (const [id, row] of rows) if (!next.has(id)) domRemoveRow(row);
    rows = next;
    for (const [id, row] of rows) X_std_dom_set(row.item, values.get(id));

    const focused = document.activeElement;
    const start = focused?.selectionStart, finish = focused?.selectionEnd, dir = focused?.selectionDirection;
    let cursor = end;
    for (const {node} of [...rows.values()].reverse()) {
      domInsert(parent, node, cursor);
      cursor = domFirst(node);
    }
    if (focused?.isConnected && focused !== document.activeElement) {
      focused.focus({preventScroll:true});
      if (start != null) focused.setSelectionRange(start, finish, dir);
    }
  }, () => { for (const row of rows.values()) domDispose(row.scope); rows.clear(); });
}
// @ X_std_dom_show : domRegion domRow domRemoveRow domInsert domDispose
function X_std_dom_show(when, render) {
  let row;
  return domRegion((parent, end) => {
    if (when([])) {
      if (!row) {
        row = domRow(() => render([]));
        domInsert(parent, row.node, end);
      }
    } else if (row) {
      domRemoveRow(row);
      row = undefined;
    }
  }, () => { if (row) domDispose(row.scope); });
}
// @ domProperty : domBind X_std_dom_effect
const domProperty = (handle, read, write) => domBind(handle, X_std_dom_effect(() => write(read([]))));
// @ X_std_dom_attr : domProperty is_tag
function X_std_dom_attr({handle}, name, read) {
  return domProperty(handle, read, value => {
    if (is_tag(value, "Some")) handle.setAttribute(name, value.fields[0]);
    else handle.removeAttribute(name);
  });
}
// @ X_std_dom_class_if : domProperty
const X_std_dom_class_if = ({handle}, name, read) =>
  domProperty(handle, read, value => handle.classList.toggle(name, value));
// @ X_std_dom_style : domProperty is_tag
function X_std_dom_style({handle}, name, read) {
  return domProperty(handle, read, value => {
    if (is_tag(value, "Some")) handle.style.setProperty(name, value.fields[0]);
    else handle.style.removeProperty(name);
  });
}
// @ X_std_dom_set_value
function X_std_dom_set_value({handle}, value) {
  if (handle.value !== value) handle.value = value;
  return null;
}
// @ X_std_dom_checked X_std_dom_set_checked
const X_std_dom_checked = ({handle}) => !!handle.checked;
const X_std_dom_set_checked = ({handle}, checked) => { handle.checked = checked; return null; };
// @ X_std_dom_focus
const X_std_dom_focus = ({handle}) => { handle.focus(); return null; };
// @ X_std_dom_prevent_default
const X_std_dom_prevent_default = ({handle}) => { handle.preventDefault(); return null; };
// @ X_std_dom_stop_propagation
const X_std_dom_stop_propagation = ({handle}) => { handle.stopPropagation(); return null; };
// @ X_std_dom_key
const X_std_dom_key = ({handle}) => handle.key ?? "";
// @ X_std_dom_target_value
const X_std_dom_target_value = ({handle}) => String(handle.target?.value ?? "");
// @ X_std_dom_target_checked
const X_std_dom_target_checked = ({handle}) => !!handle.target?.checked;
// @ domRequest : ok err is_tag
function domRequest(url, body, options, done) {
  if (is_tag(body, "Some")) options.body = body.fields[0];
  (async () => {
    let result;
    try {
      const response = await fetch(url, options);
      result = ok({status:BigInt(response.status), body:await response.text()});
    } catch (e) { result = err(e.message); }
    done([result]);
  })();
}
// @ X_std_dom_fetch : domRequest
function X_std_dom_fetch(url, method, body, done) {
  domRequest(url, body, {method}, done);
  return null;
}
// @ X_std_dom_fetch_with : domRequest domOwned
function X_std_dom_fetch_with(url, method, body, headers, done) {
  const controller = new AbortController();
  let settled = false;
  const cancel = domOwned(() => { if (!settled) controller.abort(); });
  domRequest(url, body, {method, headers, signal:controller.signal}, result => {
    settled = true;
    cancel();
    done(result);
  });
  return cancel;
}
// @ X_std_dom_pathname
const X_std_dom_pathname = () => location.pathname;
// @ X_std_dom_push_state : ok err
function X_std_dom_push_state(url) {
  try { history.pushState(null, "", url); return ok(null); }
  catch (error) { return err(error.message); }
}
// @ X_std_dom_on_popstate : domListen
const X_std_dom_on_popstate = f => domListen(globalThis, "popstate", () => f([]));
// @ X_std_dom_set_timeout : domOwned
function X_std_dom_set_timeout(ms, run) {
  const id = setTimeout(() => { cancel(); run([]); }, Number(ms));
  const cancel = domOwned(() => clearTimeout(id));
  return cancel;
}
// @ X_std_dom_set_interval : domOwned
function X_std_dom_set_interval(ms, run) {
  const id = setInterval(() => run([]), Number(ms));
  return domOwned(() => clearInterval(id));
}
// @ X_std_dom_raf : domOwned
function X_std_dom_raf(run) {
  const id = requestAnimationFrame(time => { cancel(); run([time]); });
  const cancel = domOwned(() => cancelAnimationFrame(id));
  return cancel;
}
// @ X_std_dom_storage_get : ok err some none
function X_std_dom_storage_get(key) {
  try {
    const value = localStorage.getItem(key);
    return ok(value === null ? none : some(value));
  } catch (error) { return err(error.message); }
}
// @ X_std_dom_storage_set : ok err
function X_std_dom_storage_set(key, value) {
  try { localStorage.setItem(key, value); return ok(null); }
  catch (error) { return err(error.message); }
}
// @ X_std_dom_storage_remove : ok err
function X_std_dom_storage_remove(key) {
  try { localStorage.removeItem(key); return ok(null); }
  catch (error) { return err(error.message); }
}
// @ X_std_dom_js_call : B_Json_encode B_Json_decode err
function X_std_dom_js_call(name, payload) {
  const handlers = globalThis.InstarInterop;
  if (!handlers || !Object.hasOwn(handlers, name)) return err("unknown JS handler: " + name);
  try {
    const value = handlers[name](JSON.parse(B_Json_encode(payload)));
    return B_Json_decode(JSON.stringify(value));
  } catch (error) { return err(String(error?.message ?? error)); }
}
// @ X_std_dom_ws_open X_std_dom_ws_send X_std_dom_ws_close : J ok err
function X_std_dom_ws_open(url, f) {
  try {
    const handle = new WebSocket(url);
    const event = (name, fields) => f([tag(name, fields.length, fields)]);
    handle.addEventListener("open", () => event("Opened", []));
    handle.addEventListener("message", e => {
      if (typeof e.data === "string") event("Message", [e.data]);
      else event("SocketError", ["expected WebSocket text"]);
    });
    handle.addEventListener("close", e => event("Closed", [BigInt(e.code), e.reason]));
    handle.addEventListener("error", () => event("SocketError", ["WebSocket error"]));
    return ok({handle});
  } catch (e) { return err(e.message); }
}
function X_std_dom_ws_send({handle}, value) {
  if (handle.readyState !== 1) return err("WebSocket is not open");
  try { handle.send(value); return ok(null); }
  catch (e) { return err(e.message); }
}
const X_std_dom_ws_close = ({handle}) => { handle.close(); return null; };
