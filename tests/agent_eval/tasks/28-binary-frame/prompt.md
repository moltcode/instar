# Decode length-prefixed UTF-8 frames

Accept one hex argument encoding zero or more binary records. Each record starts
with a four-byte unsigned big-endian payload length, followed by that many bytes
of UTF-8. Print one decoded payload per line. If hex is invalid, a header or payload
is truncated, or a payload is invalid UTF-8, print only `invalid`. Valid payloads
contain no newlines or NULs. A length of zero is valid.
Example: `00000002686900000000` prints `hi\n\n`.
