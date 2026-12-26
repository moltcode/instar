# Sum command-line integers

Accept zero or more signed decimal integers as command-line arguments. Print their sum
followed by a newline. If any argument is invalid, write `invalid integer` followed by
a newline to stderr, leave stdout empty and exit 2. Valid integers and sums fit Int.
Example: `2 -3 8` prints `7`.
