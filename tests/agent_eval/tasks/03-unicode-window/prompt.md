# Slice Unicode text

Accept three arguments: a UTF-8 string, a zero-based start and a length, both decimal
integers. Slice by Unicode scalar values (combining marks count separately). If the
range is out of bounds or either number is invalid, print `invalid`. A zero-length
slice at the end is valid. Print the result followed by LF. Example: `aé🍊z 1 2`
prints `é🍊`.
