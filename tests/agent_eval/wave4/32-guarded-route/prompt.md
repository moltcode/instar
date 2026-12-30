Use `std::web` to serve an ephemeral loopback POST to `/account`. Require an allowed
origin (`https://app.test`) and a matching CSRF cookie and header, then verify a
locally issued HS256 JWT. Reply with status 200 and its subject on success, 401
and `unauthorized` on JWT failure, or the CSRF middleware's status and body.
The three arguments are subject, origin, and mode. Use matching cookie and
header except in mode `csrf`, and a different signing key from the verification
key in mode `jwt`. Use fresh test keys and tokens. Shut down the listener and print `status|body`.
