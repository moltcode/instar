# Count primes in parallel

Accept zero or more bounds, each a decimal integer from 0 through 10000.
Use tasks to compute independently how many primes are at most each bound.
Print `bound=count` lines in the original argument order, keeping duplicates.
Empty input produces no output. Example: `10 2 9` prints
`10=4\n2=1\n9=4\n`.
