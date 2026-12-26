# Calculate elapsed ISO-8601 milliseconds

Accept two timestamps with seconds and optional three fractional digits, with
`Z` or signed `HH:MM` offset. Print the second instant minus the first in epoch
milliseconds; negative differences are allowed. For an invalid timestamp print
`invalid`. Assume four-digit years. Example: `2024-01-01T00:00:00Z
2024-01-01T00:00:01.501Z` prints `1501`.
