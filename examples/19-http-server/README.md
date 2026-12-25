# 19-http-server: HTTP on the net module

An HTTP/1.0 server with one task per connection and routes `/`, `/hello/<name>` and `/stats` (request and byte counters in `atomic<i64>`).

```bash
vlangc run main.vl -- serve 8080     # then: curl localhost:8080/hello/vlang
vlangc run main.vl                   # self-test: start the server, query it, 10 clients at once
```

Shows: `net.tcp_listen/accept/connect/send/recv`, partial sends, `defer net.close(fd)`, a server loop that never returns, `os.signals` for a clean Ctrl-C, `os.exit` to leave without waiting for the accept loop.
