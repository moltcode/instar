# Run a typed counter actor

Accept an initial signed integer, followed by operations `add:N`, `read`, or
`reset`. Use a typed actor to hold the counter. Add N, synchronously read and
print the current value on `read`, and restore the initial value on `reset`.
Print the final value prefixed with `final=`. All arithmetic fits Int.
Example: `5 read add:-2 read reset` prints `5\n3\nfinal=5\n`.
