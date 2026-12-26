# Read YAML service settings

Read up to 4096 bytes of YAML stdin. Expect a mapping with a string `name` and a
nested `server` mapping with an integer `port` and optional boolean `tls`.
A missing or null `tls` defaults to false. Ports must be between 1 and 65535.
Ignore extra keys. Print `name|port|http` or `name|port|https` depending on `tls`.
Print `invalid` for malformed YAML or incorrect required values or field types.
Example: `name: api\nserver: {port: 4000}` prints `api|4000|http`.
