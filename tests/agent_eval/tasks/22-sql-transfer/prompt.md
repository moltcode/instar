# Make transactional SQLite transfers

Accept a new SQLite file path, two nonnegative starting balances for accounts
`a` and `b`, and zero or more signed transfer amounts. Positive amounts move
funds from a to b; negative amounts move funds from b to a. Each transfer is
atomic. If it would make either balance negative, roll it back and continue to
the next transfer. Balances and arithmetic fit Int. Print `accepted=N` and
`a=X b=Y` on separate lines. Leave a table `accounts` on disk with columns
`name TEXT PRIMARY KEY` and `balance INTEGER NOT NULL` containing the final
balances. Zero is an accepted transfer. Example: `bank.db 5 1 7 3 -2` prints
`accepted=2\na=4 b=2\n`.
