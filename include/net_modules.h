#pragma once

// tls 与 http 模块的源码：import tls; / import http; 时与用户文件一同编译。
// 字节流由运行时提供（runtime/vlang_tls.c，基于 OpenSSL）；链接时需要 -lssl -lcrypto，
// vlangc 自己链接时会自动加上。

inline const char* const tlsModuleSource = R"vlang(
// TLS 1.2 / 1.3 client connections over TCP (OpenSSL), and plain TCP connections with the same
// interface (Config.plain) for protocols that may or may not use TLS, such as HTTP and WebSocket.
//
//     let conn = try tls.connect("example.com", 443);
//     try conn.write("GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n");
//     let reply = try conn.read_all();

extern "C" func vlang_tls_connect(host: string, port: i32, tls: i32, ca_file: string, insecure: i32,
                                  alpn: string, timeout_ms: i32) -> rawptr<void>;
extern "C" func vlang_tls_read(h: rawptr<void>, buf: rawptr<void>, cap: i32) -> i32;
extern "C" func vlang_tls_write(h: rawptr<void>, data: rawptr<void>, len: i32) -> i32;
extern "C" func vlang_tls_info(h: rawptr<void>, which: i32, buf: rawptr<void>, cap: i32) -> i32;
extern "C" func vlang_tls_fd(h: rawptr<void>) -> i32;
extern "C" func vlang_tls_close(h: rawptr<void>) -> void;
extern "C" func vlang_tls_error(buf: rawptr<void>, cap: i32) -> i32;

pub class Error extends error {
    Error(text: string) { super(text); }
}

// What the runtime last said went wrong on this thread
func __reason() -> error {
    let buf = vector<byte>(512);
    let n: i32 = 0;
    unsafe { n = vlang_tls_error(rawptr<void>(buf.span().raw_ptr()), i32(512)); }
    return new Error(string(buf.span(0, int(n))));
}

// How to connect. The zero values are the safe ones: TLS, the certificate checked against the
// system's CA store and the host name.
pub class Config {
    let ca_file: string;    // PEM file of CA certificates to trust instead of the system's
    let insecure: bool;     // do not check the certificate or the host name
    let plain: bool;        // no TLS: a plain TCP connection
    let alpn: string;       // protocols to offer, comma-separated, such as "h2,http/1.1"
    let timeout_ms: int;    // for connecting and each read or write; 0 waits as long as it takes
}

// A connection; closed when it is released, or by close()
pub class Conn {
    let handle: rawptr<void>;
    let host: readonly string;
    let port: readonly int;

    Conn(handle: rawptr<void>, host: string, port: int) {
        this.handle = handle;
        this.host = host;
        this.port = port;
    }
    ~Conn() { this.close(); }

    func __open() -> bool {
        let a: u64 = 0;
        unsafe { a = u64(this.handle.addr()); }
        return a != 0;
    }

    // Up to max bytes, as soon as some arrive; "" at the end of the stream
    func read(max: int) -> (string, error) {
        let buf = vector<byte>(max);
        let n, err = this.read_into(buf.span());
        if (err != nil) { return "", err; }
        return string(buf.span(0, n)), nil;
    }

    // Up to buf.len() bytes into buf, as soon as some arrive: the count, 0 at the end
    func read_into(buf: span<byte>) -> (int, error) {
        if (!this.__open()) { return 0, new Error("read: connection closed"); }
        if (buf.len() == 0) { return 0, nil; }
        let n: i32 = 0;
        unsafe { n = vlang_tls_read(this.handle, rawptr<void>(buf.raw_ptr()), i32(buf.len())); }
        if (n < 0) { return 0, __reason(); }
        return int(n), nil;
    }

    // Everything until the other side closes the connection
    func read_all() -> (string, error) {
        let out = vector<byte>();
        let chunk = vector<byte>(16384);
        while (true) {
            let n, err = this.read_into(chunk.span());
            if (err != nil) { return "", err; }
            if (n == 0) { break; }
            let at = out.len();
            out.resize(at + n);
            out.span(at, n).copy_from(chunk.span(0, n));
        }
        return string(out.span()), nil;
    }

    // All of data
    func write(data: string) -> error { return this.write_bytes(data.bytes()); }

    func write_bytes(data: span<readonly byte>) -> error {
        if (!this.__open()) { return new Error("write: connection closed"); }
        if (data.len() == 0) { return nil; }
        let rc: i32 = 0;
        unsafe { rc = vlang_tls_write(this.handle, rawptr<void>(data.raw_ptr()), i32(data.len())); }
        if (rc < 0) { return __reason(); }
        return nil;
    }

    func __info(which: int) -> string {
        if (!this.__open()) { return ""; }
        let buf = vector<byte>(64);
        let n: i32 = 0;
        unsafe { n = vlang_tls_info(this.handle, i32(which), rawptr<void>(buf.span().raw_ptr()), i32(64)); }
        return string(buf.span(0, int(n)));
    }

    // The TLS version, such as "TLSv1.3"; "" for a plain connection
    func protocol() -> string { return this.__info(0); }
    // The protocol the server chose from Config.alpn, or ""
    func alpn() -> string { return this.__info(1); }

    // The socket, for sys.poll; -1 once closed
    func fd() -> int {
        if (!this.__open()) { return -1; }
        let n: i32 = 0;
        unsafe { n = vlang_tls_fd(this.handle); }
        return int(n);
    }

    func close() -> void {
        if (!this.__open()) { return; }
        unsafe {
            vlang_tls_close(this.handle);
            this.handle = rawptr<void>(u64(0));
        }
    }
}

// A TLS connection to host:port, checked against the system's CA store
pub func connect(host: string, port: int) -> (Conn, error) { return dial(host, port, new Config()); }

// A connection to host:port as config says
pub func dial(host: string, port: int, config: Config) -> (Conn, error) {
    let use_tls = 1;
    if (config.plain) { use_tls = 0; }
    let insecure = 0;
    if (config.insecure) { insecure = 1; }
    let h: rawptr<void>;
    let a: u64 = 0;
    unsafe {
        h = vlang_tls_connect(host, i32(port), i32(use_tls), config.ca_file, i32(insecure), config.alpn,
                              i32(config.timeout_ms));
        a = u64(h.addr());
    }
    if (a == 0) { return nil, __reason(); }
    return new Conn(h, host, port), nil;
}
)vlang";

inline const char* const httpModuleSource = R"vlang(
// An HTTP/1.1 client over tls: GET and other requests to http:// and https:// URLs, with
// Content-Length and chunked bodies, and redirects followed for GET and HEAD.
//
//     let r = try http.get("https://example.com/");
//     println(r.status, r.header("content-type"), r.body.len());

import tls;

pub class Error extends error {
    Error(text: string) { super(text); }
}

pub class Url {
    let scheme: string;     // "http" or "https"
    let host: string;       // without brackets for IPv6
    let port: int;
    let path: string;       // with the query; "/" at least

    // "host" or "host:port" as the Host header has it
    func authority() -> string {
        let h = this.host;
        if (h.contains(":")) { h = "[" + h + "]"; }
        if ((this.scheme == "http" && this.port == 80) || (this.scheme == "https" && this.port == 443)) { return h; }
        return f"{h}:{this.port}";
    }

    func text() -> string { return f"{this.scheme}://{this.authority()}{this.path}"; }
}

func __first_of(s: string, chars: string) -> int {
    for (let i = 0; i < s.len(); i += 1) {
        for c in chars { if (s[i] == c) { return i; } }
    }
    return -1;
}

func __parse_port(s: string) -> int {
    if (s.len() == 0 || s.len() > 5) { return -1; }
    let n = 0;
    for c in s {
        if (c < byte(48) || c > byte(57)) { return -1; }
        n = n * 10 + int(c) - 48;
    }
    if (n < 1 || n > 65535) { return -1; }
    return n;
}

// The parts of an absolute http:// or https:// URL
pub func parse_url(url: string) -> (Url, error) {
    let sep = url.find("://");
    if (sep <= 0) { return nil, new Error(f"{url}: not an absolute URL"); }
    let u = new Url();
    u.scheme = url.substr(0, sep).to_lower();
    if (u.scheme != "http" && u.scheme != "https") { return nil, new Error(f"{url}: unsupported scheme {u.scheme}"); }
    let rest = url.substr(sep + 3, -1);
    let cut = __first_of(rest, "/?#");
    let auth = rest;
    u.path = "/";
    if (cut >= 0) {
        auth = rest.substr(0, cut);
        let p = rest.substr(cut, -1);
        let hash = p.find("#");
        if (hash >= 0) { p = p.substr(0, hash); }
        if (p.len() > 0 && p[0] == byte(63)) { p = "/" + p; }   // "?q" -> "/?q"
        if (p.len() > 0) { u.path = p; }
    }
    let at = auth.find("@");
    if (at >= 0) { auth = auth.substr(at + 1, -1); }        // user:password@ is not sent
    u.port = 80;
    if (u.scheme == "https") { u.port = 443; }
    let port_text = "";
    if (auth.len() > 0 && auth[0] == byte(91)) {            // [IPv6]:port
        let close = auth.find("]");
        if (close < 0) { return nil, new Error(f"{url}: bad IPv6 address"); }
        u.host = auth.substr(1, close - 1);
        let after = auth.substr(close + 1, -1);
        if (after.len() > 0) {
            if (after[0] != byte(58)) { return nil, new Error(f"{url}: bad host"); }
            port_text = after.substr(1, -1);
        }
    } else {
        let colon = auth.find(":");
        u.host = auth;
        if (colon >= 0) {
            u.host = auth.substr(0, colon);
            port_text = auth.substr(colon + 1, -1);
        }
    }
    if (u.host.len() == 0) { return nil, new Error(f"{url}: no host"); }
    if (port_text.len() > 0) {
        u.port = __parse_port(port_text);
        if (u.port < 0) { return nil, new Error(f"{url}: bad port {port_text}"); }
    }
    return u, nil;
}

// Where a Location header points, from the URL it came from
func __resolve(base: Url, location: string) -> string {
    if (location.find("://") > 0) { return location; }
    let origin = f"{base.scheme}://{base.authority()}";
    if (location.len() >= 2 && location.substr(0, 2) == "//") { return base.scheme + ":" + location; }
    if (location.len() > 0 && location[0] == byte(47)) { return origin + location; }
    let dir = base.path;
    let q = dir.find("?");
    if (q >= 0) { dir = dir.substr(0, q); }
    let last = 0;
    for (let i = 0; i < dir.len(); i += 1) { if (dir[i] == byte(47)) { last = i; } }
    return origin + dir.substr(0, last + 1) + location;
}

pub class Request {
    let method: string;                 // "GET" when empty
    let url: string;
    let headers: map<string, string>;   // sent as given; Host, Content-Length and Connection are set
    let body: string;
    let ca_file: string;                // as tls.Config
    let insecure: bool;
    let timeout_ms: int;                // for connecting and each read; 0 means 30 s
    let max_redirects: int;             // followed for GET and HEAD, and 303 after any method; 0 means 5, -1 none
}

// A request to fill in before send()
pub func request(method: string, url: string) -> Request {
    let r = new Request();
    r.method = method;
    r.url = url;
    return r;
}

pub class Response {
    let status: int;
    let reason: string;
    let version: string;                // "HTTP/1.1"
    let headers: map<string, string>;   // names in lower case; repeated headers joined with ", "
    let body: string;
    let url: string;                    // the URL that answered, after redirects

    // A header's value, "" when there is none; the name in any case
    func header(name: string) -> string {
        let key = name.to_lower();
        if (this.headers.contains(key)) { return this.headers[key]; }
        return "";
    }

    func ok() -> bool { return this.status >= 200 && this.status < 300; }
}

pub func get(url: string) -> (Response, error) { return send(request("GET", url)); }

pub func post(url: string, content_type: string, body: string) -> (Response, error) {
    let r = request("POST", url);
    r.headers["Content-Type"] = content_type;
    r.body = body;
    return send(r);
}

// Sends req, following redirects as max_redirects says
pub func send(req: Request) -> (Response, error) {
    let method = req.method.trim().to_upper();
    if (method.len() == 0) { method = "GET"; }
    let body = req.body;
    let url = req.url;
    let limit = req.max_redirects;
    if (limit == 0) { limit = 5; }
    if (limit < 0) { limit = 0; }
    let hops = 0;
    while (true) {
        let u, err = parse_url(url);
        if (err != nil) { return nil, err; }
        let resp, err2 = __exchange(u, method, req, body);
        if (err2 != nil) { return nil, err2; }
        resp.url = url;
        let s = resp.status;
        let loc = resp.header("location");
        let redirect = (s == 301 || s == 302 || s == 303 || s == 307 || s == 308) && loc.len() > 0;
        let follows = s == 303 || method == "GET" || method == "HEAD";
        if (!redirect || !follows || hops >= limit) { return resp, nil; }
        hops += 1;
        url = __resolve(u, loc);
        if (s == 303 && method != "HEAD") {
            method = "GET";
            body = "";
        }
    }
    return nil, nil;
}

// Bytes from the connection, read in blocks
class __Reader {
    let conn: tls.Conn;
    let buf: vector<byte>;
    let pos: int;
    let end: int;
    let eof: bool;

    __Reader(conn: tls.Conn) {
        this.conn = conn;
        this.buf = vector<byte>(32768);
    }

    // More bytes after end; false at the end of the stream
    func fill() -> (bool, error) {
        if (this.eof) { return false, nil; }
        if (this.pos > 0 && this.pos == this.end) {
            this.pos = 0;
            this.end = 0;
        }
        if (this.end == this.buf.len()) {
            if (this.pos > 0) {
                let n = this.end - this.pos;
                let tmp = vector<byte>(n);
                tmp.span().copy_from(this.buf.span(this.pos, n));
                this.buf.span(0, n).copy_from(tmp.span());
                this.pos = 0;
                this.end = n;
            } else {
                this.buf.resize(this.buf.len() * 2);
            }
        }
        let n, err = this.conn.read_into(this.buf.span(this.end, this.buf.len() - this.end));
        if (err != nil) { return false, err; }
        if (n == 0) {
            this.eof = true;
            return false, nil;
        }
        this.end += n;
        return true, nil;
    }

    // One line without its line break; ok false at the end of the stream
    func line() -> (string, bool, error) {
        let scan = this.pos;
        while (true) {
            for (let i = scan; i < this.end; i += 1) {
                if (this.buf[i] == byte(10)) {
                    let stop = i;
                    if (stop > this.pos && this.buf[stop - 1] == byte(13)) { stop -= 1; }
                    let s = string(this.buf.span(this.pos, stop - this.pos));
                    this.pos = i + 1;
                    return s, true, nil;
                }
            }
            if (this.end - this.pos > 65536) { return "", false, new Error("response line too long"); }
            scan = this.end - this.pos;
            let more, err = this.fill();
            if (err != nil) { return "", false, err; }
            scan = this.pos + scan;
            if (!more) { return "", false, nil; }
        }
        return "", false, nil;
    }

    // n bytes (exactly; fewer only at the end of the stream) onto out
    func take(n: int, out: vector<byte>) -> error {
        let left = n;
        while (left > 0) {
            if (this.pos == this.end) {
                let more, err = this.fill();
                if (err != nil) { return err; }
                if (!more) { return new Error("connection closed in the middle of the body"); }
            }
            let k = this.end - this.pos;
            if (k > left) { k = left; }
            let at = out.len();
            out.resize(at + k);
            out.span(at, k).copy_from(this.buf.span(this.pos, k));
            this.pos += k;
            left -= k;
        }
        return nil;
    }

    // Everything until the end of the stream onto out
    func rest(out: vector<byte>) -> error {
        while (true) {
            let k = this.end - this.pos;
            if (k > 0) {
                let at = out.len();
                out.resize(at + k);
                out.span(at, k).copy_from(this.buf.span(this.pos, k));
                this.pos = this.end;
            }
            let more, err = this.fill();
            if (err != nil) { return err; }
            if (!more) { return nil; }
        }
        return nil;
    }
}

func __hex(s: string) -> int {
    let t = s;
    let semi = t.find(";");
    if (semi >= 0) { t = t.substr(0, semi); }
    t = t.trim();
    if (t.len() == 0 || t.len() > 15) { return -1; }
    let n = 0;
    for c in t {
        let d = -1;
        if (c >= byte(48) && c <= byte(57)) { d = int(c) - 48; }
        else if (c >= byte(97) && c <= byte(102)) { d = int(c) - 87; }
        else if (c >= byte(65) && c <= byte(70)) { d = int(c) - 55; }
        if (d < 0) { return -1; }
        n = n * 16 + d;
    }
    return n;
}

// One request and its response on a new connection
func __exchange(u: Url, method: string, req: Request, body: string) -> (Response, error) {
    let cfg = new tls.Config();
    cfg.plain = u.scheme == "http";
    cfg.ca_file = req.ca_file;
    cfg.insecure = req.insecure;
    cfg.timeout_ms = req.timeout_ms;
    if (cfg.timeout_ms == 0) { cfg.timeout_ms = 30000; }
    if (!cfg.plain) { cfg.alpn = "http/1.1"; }
    let conn, err = tls.dial(u.host, u.port, cfg);
    if (err != nil) { return nil, err; }

    let given: map<string, bool>;
    let head = f"{method} {u.path} HTTP/1.1\r\nHost: {u.authority()}\r\n";
    for name in req.headers {
        let key = name.to_lower();
        if (key == "host" || key == "content-length" || key == "connection" || key == "transfer-encoding") { continue; }
        given[key] = true;
        head = head + f"{name}: {req.headers[name]}\r\n";
    }
    if (!given.contains("user-agent")) { head = head + "User-Agent: vlang-http/1.0\r\n"; }
    if (!given.contains("accept")) { head = head + "Accept: */*\r\n"; }
    if (!given.contains("accept-encoding")) { head = head + "Accept-Encoding: identity\r\n"; }
    if (body.len() > 0 || method == "POST" || method == "PUT" || method == "PATCH") {
        head = head + f"Content-Length: {body.len()}\r\n";
    }
    head = head + "Connection: close\r\n\r\n";
    let werr = conn.write(head);
    if (werr == nil && body.len() > 0) { werr = conn.write(body); }
    if (werr != nil) { return nil, werr; }

    let r = new __Reader(conn);
    let resp = new Response();
    // The status line; 1xx answers before the real one are skipped
    while (true) {
        let status_line, ok, lerr = r.line();
        if (lerr != nil) { return nil, lerr; }
        if (!ok) { return nil, new Error(f"{u.text()}: connection closed before a response"); }
        let parts = status_line.split(" ");
        if (parts.len() < 2 || parts[0].len() < 5 || parts[0].substr(0, 5) != "HTTP/") {
            return nil, new Error(f"{u.text()}: not an HTTP response: {status_line}");
        }
        resp.version = parts[0];
        let code = __parse_port(parts[1]);
        if (code < 100 || code > 999) { return nil, new Error(f"{u.text()}: bad status {parts[1]}"); }
        resp.status = code;
        resp.reason = "";
        if (parts.len() > 2) { resp.reason = status_line.substr(parts[0].len() + parts[1].len() + 2, -1); }
        resp.headers = map<string, string>();
        while (true) {
            let line, hok, herr = r.line();
            if (herr != nil) { return nil, herr; }
            if (!hok || line.len() == 0) { break; }
            let colon = line.find(":");
            if (colon <= 0) { continue; }
            let key = line.substr(0, colon).trim().to_lower();
            let value = line.substr(colon + 1, -1).trim();
            if (resp.headers.contains(key)) { resp.headers[key] = resp.headers[key] + ", " + value; }
            else { resp.headers[key] = value; }
        }
        if (code >= 200 || code == 101) { break; }
    }

    let out = vector<byte>();
    let s = resp.status;
    let no_body = method == "HEAD" || s == 204 || s == 304 || s == 101;
    if (!no_body) {
        if (resp.header("transfer-encoding").to_lower().contains("chunked")) {
            while (true) {
                let size_line, ok, cerr = r.line();
                if (cerr != nil) { return nil, cerr; }
                if (!ok) { return nil, new Error(f"{u.text()}: connection closed in a chunked body"); }
                let size = __hex(size_line);
                if (size < 0) { return nil, new Error(f"{u.text()}: bad chunk size {size_line}"); }
                if (size == 0) {
                    // Trailers up to the empty line
                    while (true) {
                        let t, tok, terr = r.line();
                        if (terr != nil) { return nil, terr; }
                        if (!tok || t.len() == 0) { break; }
                    }
                    break;
                }
                let terr = r.take(size, out);
                if (terr != nil) { return nil, terr; }
                let _, _, eerr = r.line();      // the line break after the chunk
                if (eerr != nil) { return nil, eerr; }
            }
        } else if (resp.headers.contains("content-length")) {
            let n, perr = parse_int(resp.headers["content-length"]);
            if (perr != nil || n < 0) { return nil, new Error(f"{u.text()}: bad Content-Length"); }
            let terr = r.take(int(n), out);
            if (terr != nil) { return nil, terr; }
        } else {
            let rerr = r.rest(out);
            if (rerr != nil) { return nil, rerr; }
        }
    }
    resp.body = string(out.span());
    conn.close();
    return resp, nil;
}
)vlang";
