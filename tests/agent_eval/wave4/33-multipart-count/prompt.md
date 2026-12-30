Read a multipart body from stdin and take its Content-Type header as the first
argument. Send one loopback POST to an ephemeral `http::serve_upload` listener.
Use `web::multipart` with at most four parts and 1024 bytes per part. On success
print `200|fields|files|bytes`, where the last value is the total of file data
bytes only. On parser rejection print `400|invalid`. Shut down the listener.
