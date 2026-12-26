# Decode ordered URL query fields

Accept one raw URL query string without the leading question mark. Split it on
`&`, skip empty fields, and partition each field at its first `=` (a missing
equals means an empty value). Decode both pieces as form fields: `+` becomes a
space and percent escapes decode UTF-8 bytes. Preserve duplicate keys and input
order. Print `key<TAB>value` lines, or only `invalid` for a malformed escape or
invalid UTF-8. Decoded fields do not contain tabs, line breaks, or NULs.
Example: `a=1&a=2&name=red+pear` prints three lines.
