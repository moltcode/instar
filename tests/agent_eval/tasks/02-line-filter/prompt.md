# Filter lines from stdin

Accept one argument, a nonempty ASCII search term. Read up to 4096 bytes of UTF-8
stdin. Print each line containing the search term under ASCII case-insensitive
comparison, preserving the original line content and input order. Lines end in LF
and the last LF is optional. End each emitted line with LF. Example: term `fox`
and input `FOX\ncat\nRed fox` produce `FOX\nRed fox\n`.
