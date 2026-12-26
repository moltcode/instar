# Restart a supervised worker

Accept an initial integer and one or more integer deltas. Start a permanent typed
counter worker under a supervisor. For each delta, add it to the worker state
and print `before=<current value>`. Then stop the worker, wait for the replacement
worker under the same registry name, and print `after=<replacement value>`. The
replacement starts at the initial value. Stop the supervisor after the last
operation. At most three deltas and all arithmetic fits Int.
Example: `10 3 -2` prints `before=13\nafter=10\nbefore=8\nafter=10\n`.
