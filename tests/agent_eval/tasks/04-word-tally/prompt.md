# Make a sorted word histogram

Read up to 4096 bytes of ASCII stdin. Split on ASCII whitespace and lowercase each
word. Punctuation within words is significant. Print one `word=count` line per
distinct word in ascending lexicographic word order. No input words means no output.
Example: `Pear fig pear` produces `fig=1\npear=2\n`.
