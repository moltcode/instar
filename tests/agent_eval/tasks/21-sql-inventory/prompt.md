# Update a SQLite inventory

Accept a new SQLite file path followed by zero or more commands. Create a table
`stock` with columns `name TEXT PRIMARY KEY` and `qty INTEGER NOT NULL`.
`put:name:qty` inserts or overwrites a quantity; `del:name` removes the row
if present. Quantities are signed integers; names are nonempty and contain no
colons, equals signs, or line breaks. Print the final rows as `name=qty` lines
in ascending name order. Leave the database on disk with these rows.
Example: `stock.db put:fig:2 put:fig:4 put:pear:1 del:pear` prints `fig=4`.
