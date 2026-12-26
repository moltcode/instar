# Fetch a JSON count over HTTP

Accept a loopback HTTP base URL without a trailing slash and a nonempty resource
name. Percent-encode the name as one path segment and GET `/count/<name>`.
For status 200 with a JSON response object containing integer `count`, print
the count. For invalid JSON or a missing or wrong-typed count print `invalid`.
For another HTTP status print `status=<status>`. Use a bounded HTTP timeout.
Example: resource `red pear` requests `/count/red%20pear`.
