# Normalize a JSON contact list

Read up to 4096 bytes of JSON stdin. Expect an array of objects with string
`name` and optional string `email`. A null or missing email is absent. Trim
ASCII whitespace from names and emails and ASCII-lowercase the emails.
Discard rows with an empty trimmed name. Print a JSON array of objects with
`name` and `email` in input order, using JSON null for absent emails.
Print `invalid` for malformed JSON or wrong types. Grading ignores JSON spacing
and object key order. Example: `[{"name":" Sam "}]` yields
`[{"name":"Sam","email":null}]`.
