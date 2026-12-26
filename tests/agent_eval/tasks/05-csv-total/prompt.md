# Total a CSV column

Read up to 4096 bytes of UTF-8 stdin. The first row must be `name,qty`.
Each subsequent row has exactly two fields. `name` is either an unquoted nonempty
field without commas or quotes, or a double-quoted field which may contain commas,
with doubled quotes representing a quote. A quoted name may be empty. `qty` is an
unquoted signed decimal integer with no whitespace. No field contains a line break.
Use LF row endings with an optional final LF. Print the sum or `invalid` for a bad
header or row. Empty lines other than the optional final LF are invalid. Quantities
and sums fit Int. Example: `name,qty\n"pear, red",3\nfig,-1` prints `2`.
