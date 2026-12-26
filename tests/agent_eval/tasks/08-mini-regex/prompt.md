# Match a small regular expression

Accept a pattern and a UTF-8 string as two arguments. Print `yes` if the pattern
matches the whole string, otherwise `no`. Pattern atoms are ASCII letters or `.`,
which matches any one Unicode scalar. An optional `*` after an atom allows zero or
more repetitions of that atom. Patterns are valid and at most 12 characters, strings
at most 16 scalars. The empty pattern matches only empty input. Example: `a.*b axxb`
prints `yes`.
