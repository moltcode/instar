# Merge closed intervals

Accept zero or more closed integer intervals as arguments `start:end` with start <=
end. Sort by start and merge intervals that overlap, including a shared endpoint.
Consecutive but disjoint intervals stay separate. Print one merged `start:end`
interval per line in increasing start order. Empty input produces no output.
Example: `4:5 0:2 2:4 8:8` prints `0:5\n8:8\n`.
