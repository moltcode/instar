# Hash text and verify an expected digest

Accept a UTF-8 string and a lowercase expected SHA-256 digest in hex. Print the
actual SHA-256 digest in lowercase hex, followed by a second line containing
`match` if it equals the expected digest or `mismatch` otherwise. Hash the exact
argument bytes, with no added newline. Use the standard crypto library.
Example: the SHA-256 digest of the empty argument starts with `e3b0c442`.
