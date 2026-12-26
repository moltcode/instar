# Transcode hex to Base64url

Accept one argument of hexadecimal digits (upper or lower case). Decode it as
bytes and print their unpadded RFC 4648 URL-safe Base64 encoding followed by LF.
An empty input encodes to an empty line. Print `invalid` for odd length or any
non-hex character. Example: `fbff` prints `-_8`.
