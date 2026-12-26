# Fan out requests to a loopback service

Start an HTTP server on 127.0.0.1 using an OS-assigned port. Serve GET
`/square/N` with status 200 and the decimal square of signed integer N as a
text body. Reply to other paths with status 404 and body `missing`.
For each command-line argument (an integer within -10000..10000, or the word
`missing`), start a concurrent client task requesting `/square/N` or
`/missing` from the server. Print `status:body` lines in argument order.
Close the listener before exit. Example: `3 missing -4` prints
`200:9\n404:missing\n200:16\n`.
