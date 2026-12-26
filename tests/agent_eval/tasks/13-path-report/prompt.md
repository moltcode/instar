# Report normalized path parts

Accept two POSIX path arguments, a base and a path to join to it. An absolute second
argument replaces the base. Collapse redundant slashes and dot segments, and resolve
parent segments lexically, preserving leading parents on relative paths. Print
`normalized|dirname|basename` followed by LF. Root has dirname and basename `/`;
a relative path with no slash has dirname `.`; an empty normalized path is `.`.
Paths do not contain newlines or pipes. No filesystem lookup is needed.
Example: `docs/old ../new/a.txt` prints `docs/new/a.txt|docs/new|a.txt`.
