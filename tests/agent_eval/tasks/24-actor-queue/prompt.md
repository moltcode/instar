# Serve a bounded FIFO queue

Accept a positive capacity as the first argument and any number of commands
`push:value`, `pop`, or `size`. Values are nonempty UTF-8 strings without
colon or line breaks. Use a typed actor and synchronous replies. A push prints
`ok` and queues the value, or prints `full` when at capacity. Pop prints
`value:<item>` for the oldest item and removes it, or prints `empty`.
Size prints the decimal queue size. Print one line per command.
Example: `1 push:a push:b pop pop` prints `ok\nfull\nvalue:a\nempty\n`.
