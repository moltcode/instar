# Decode and validate character runs

Accept one argument in the format `count:character,count:character,...`, with the
empty argument representing no runs. Counts are unsigned decimal integers from 1
through 100, leading zeroes allowed. A character is exactly one Unicode scalar
other than comma, colon or a line break. Print the decoded string followed by LF,
or print `invalid` if the encoding is malformed. Input has at most 32 runs.
Example: `2:a,3:é,1:a` prints `aaéééa`.
