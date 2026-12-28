/* vlang_tls.c - byte streams for the tls and http modules (include/net_modules.h): a TCP
 * connection, with TLS 1.2 or 1.3 over it through OpenSSL unless it is plain.
 *
 * Programs that import tls or http link -lssl -lcrypto (vlangc adds them when it links). A
 * runtime built without OpenSSL's headers still has these functions; TLS connections then fail
 * with "TLS is not available". The object file is only linked into programs that use it. */

#include "vlang_rt.h"

#include <errno.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>

#if defined(__has_include)
#if __has_include(<openssl/ssl.h>)
#define VLANG_HAVE_SSL 1
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif
#endif

typedef struct vlang_stream {
    int fd;
#ifdef VLANG_HAVE_SSL
    SSL *ssl;
    SSL_CTX *ctx;   // owned when the connection has its own CA file, else the shared one
    int own_ctx;
#endif
} vlang_stream;

static _Thread_local char last_error[512];

static void set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_error, sizeof(last_error), fmt, ap);
    va_end(ap);
}

// The last error of this thread, copied into buf; returns its length
int32_t vlang_tls_error(void *buf, int32_t cap)
{
    size_t n = strlen(last_error);
    if (cap <= 0) return (int32_t)n;
    if (n > (size_t)cap) n = (size_t)cap;
    memcpy(buf, last_error, n);
    return (int32_t)n;
}

static int tcp_connect(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    VLANG_BLOCK_BEGIN();
    int rc = getaddrinfo(host, port_str, &hints, &res);
    VLANG_BLOCK_END();
    if (rc != 0) {
        set_error("%s: %s", host, gai_strerror(rc));
        return -1;
    }
    int fd = -1, err = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            err = errno;
            continue;
        }
        if (timeout_ms > 0) {
            struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        }
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        VLANG_BLOCK_BEGIN();
        rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        VLANG_BLOCK_END();
        if (rc == 0) break;
        err = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        set_error("connect to %s port %d: %s", host, port, strerror(err));
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

#ifdef VLANG_HAVE_SSL
static SSL_CTX *shared_ctx;
static pthread_once_t shared_once = PTHREAD_ONCE_INIT;

// Where vOS and common Linux systems keep their CA bundle, for an OpenSSL built elsewhere
static const char *const ca_bundles[] = {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/ssl/cert.pem",
    "/etc/pki/tls/certs/ca-bundle.crt",
};

static SSL_CTX *new_ctx(const char *ca_file)
{
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return NULL;
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
    if (ca_file && ca_file[0]) {
        if (SSL_CTX_load_verify_locations(ctx, ca_file, NULL) != 1) {
            set_error("%s: cannot load CA certificates", ca_file);
            SSL_CTX_free(ctx);
            return NULL;
        }
    } else {
        SSL_CTX_set_default_verify_paths(ctx);
        for (size_t i = 0; i < sizeof(ca_bundles) / sizeof(ca_bundles[0]); i++) {
            if (access(ca_bundles[i], R_OK) == 0) {
                SSL_CTX_load_verify_locations(ctx, ca_bundles[i], NULL);
                break;
            }
        }
    }
    return ctx;
}

static void make_shared_ctx(void) { shared_ctx = new_ctx(NULL); }

static void ssl_error(const char *what)
{
    unsigned long e = ERR_get_error();
    if (e) {
        char msg[256];
        ERR_error_string_n(e, msg, sizeof(msg));
        set_error("%s: %s", what, msg);
    } else if (errno) {
        set_error("%s: %s", what, strerror(errno));
    } else {
        set_error("%s: connection closed", what);
    }
    ERR_clear_error();
}
#endif

/* Connects to host:port; with tls, does the handshake, checking the certificate against ca_file
 * (or the system's CA store) and the host name unless insecure. alpn is a comma-separated list
 * of protocols to offer, or "". NULL on failure (vlang_tls_error says why). */
static void vlang_tls_ignore_sigpipe(void)
{
    struct sigaction old;
    if (sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
}

void *vlang_tls_connect(const char *host, int32_t port, int32_t tls, const char *ca_file,
                        int32_t insecure, const char *alpn, int32_t timeout_ms, const char *server_name)
{
    // The name the certificate must have (and SNI): server_name when given, else host
    // OpenSSL writes to the socket with write(): a peer that has gone would end the program with
    // SIGPIPE. Unless the program chose what SIGPIPE does, it is ignored, so the write fails instead
    static pthread_once_t pipe_once = PTHREAD_ONCE_INIT;
    pthread_once(&pipe_once, vlang_tls_ignore_sigpipe);
    const char *name = server_name && server_name[0] ? server_name : host;
    vlang_stream *s = calloc(1, sizeof(*s));
    if (!s) {
        set_error("out of memory");
        return NULL;
    }
    s->fd = tcp_connect(host, port, timeout_ms);
    if (s->fd < 0) {
        free(s);
        return NULL;
    }
    if (!tls) return s;
#ifdef VLANG_HAVE_SSL
    if (ca_file && ca_file[0]) {
        s->ctx = new_ctx(ca_file);
        s->own_ctx = 1;
    } else {
        pthread_once(&shared_once, make_shared_ctx);
        s->ctx = shared_ctx;
    }
    if (!s->ctx || !(s->ssl = SSL_new(s->ctx))) {
        if (!last_error[0]) ssl_error("TLS setup");
        goto fail;
    }
    SSL_set_fd(s->ssl, s->fd);
    struct in6_addr ip;
    int is_ip = inet_pton(AF_INET, name, &ip) == 1 || inet_pton(AF_INET6, name, &ip) == 1;
    if (!is_ip) SSL_set_tlsext_host_name(s->ssl, name);  // SNI is for names only
    if (!insecure) {
        SSL_set_verify(s->ssl, SSL_VERIFY_PEER, NULL);
        X509_VERIFY_PARAM *param = SSL_get0_param(s->ssl);
        if (is_ip) X509_VERIFY_PARAM_set1_ip_asc(param, name);
        else SSL_set1_host(s->ssl, name);
    }
    if (alpn && alpn[0]) {
        unsigned char wire[256];
        size_t n = 0;
        for (const char *p = alpn; *p && n < sizeof(wire) - 1;) {
            const char *end = strchr(p, ',');
            size_t len = end ? (size_t)(end - p) : strlen(p);
            if (len > 0 && len < 256 && n + 1 + len <= sizeof(wire)) {
                wire[n++] = (unsigned char)len;
                memcpy(wire + n, p, len);
                n += len;
            }
            p += len + (end ? 1 : 0);
        }
        SSL_set_alpn_protos(s->ssl, wire, (unsigned)n);
    }
    ERR_clear_error();
    errno = 0;
    VLANG_BLOCK_BEGIN();
    int rc = SSL_connect(s->ssl);
    VLANG_BLOCK_END();
    if (rc != 1) {
        long v = SSL_get_verify_result(s->ssl);
        if (v != X509_V_OK) {
            set_error("TLS handshake with %s: certificate verify failed: %s", host,
                      X509_verify_cert_error_string(v));
            ERR_clear_error();
        } else {
            char what[300];
            snprintf(what, sizeof(what), "TLS handshake with %s", host);
            ssl_error(what);
        }
        goto fail;
    }
    return s;
fail:
    if (s->ssl) SSL_free(s->ssl);
    if (s->own_ctx && s->ctx) SSL_CTX_free(s->ctx);
    close(s->fd);
    free(s);
    return NULL;
#else
    (void)ca_file; (void)insecure; (void)alpn;
    set_error("TLS is not available: the vLang runtime was built without OpenSSL");
    close(s->fd);
    free(s);
    return NULL;
#endif
}

// Up to cap bytes into buf: the count, 0 at the end of the stream, -1 on error
int32_t vlang_tls_read(void *h, void *buf, int32_t cap)
{
    vlang_stream *s = h;
    if (!s || cap <= 0) return 0;
#ifdef VLANG_HAVE_SSL
    if (s->ssl) {
        ERR_clear_error();
        errno = 0;
        VLANG_BLOCK_BEGIN();
        int n = SSL_read(s->ssl, buf, cap);
        VLANG_BLOCK_END();
        if (n > 0) return n;
        int e = SSL_get_error(s->ssl, n);
        if (e == SSL_ERROR_ZERO_RETURN) return 0;
        // A peer that closes without close_notify: treated as the end, as browsers do
        if (e == SSL_ERROR_SYSCALL && errno == 0) {
            ERR_clear_error();
            return 0;
        }
        if (e == SSL_ERROR_SSL && ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
            ERR_clear_error();
            return 0;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            set_error("read: timed out");
            ERR_clear_error();
            return -1;
        }
        ssl_error("read");
        return -1;
    }
#endif
    VLANG_BLOCK_BEGIN();
    ssize_t n = recv(s->fd, buf, (size_t)cap, 0);
    VLANG_BLOCK_END();
    if (n < 0) {
        set_error("read: %s", errno == EAGAIN || errno == EWOULDBLOCK ? "timed out" : strerror(errno));
        return -1;
    }
    return (int32_t)n;
}

// All len bytes of data: 0, or -1 on error
int32_t vlang_tls_write(void *h, const void *data, int32_t len)
{
    vlang_stream *s = h;
    if (!s) return -1;
    const char *p = data;
    while (len > 0) {
#ifdef VLANG_HAVE_SSL
        if (s->ssl) {
            ERR_clear_error();
            errno = 0;
            VLANG_BLOCK_BEGIN();
            int n = SSL_write(s->ssl, p, len);
            VLANG_BLOCK_END();
            if (n <= 0) {
                ssl_error("write");
                return -1;
            }
            p += n;
            len -= n;
            continue;
        }
#endif
#ifdef MSG_NOSIGNAL
        int flags = MSG_NOSIGNAL;
#else
        int flags = 0;
#endif
        VLANG_BLOCK_BEGIN();
        ssize_t n = send(s->fd, p, (size_t)len, flags);
        VLANG_BLOCK_END();
        if (n < 0) {
            if (errno == EINTR) continue;
            set_error("write: %s", strerror(errno));
            return -1;
        }
        p += n;
        len -= (int32_t)n;
    }
    return 0;
}

// The protocol version ("TLSv1.3", "" for a plain connection), or the ALPN protocol the server
// chose (which = 1), copied into buf; returns the length
int32_t vlang_tls_info(void *h, int32_t which, void *buf, int32_t cap)
{
    vlang_stream *s = h;
    const char *v = "";
    size_t n = 0;
#ifdef VLANG_HAVE_SSL
    if (s && s->ssl) {
        if (which == 0) {
            v = SSL_get_version(s->ssl);
        } else {
            const unsigned char *a = NULL;
            unsigned len = 0;
            SSL_get0_alpn_selected(s->ssl, &a, &len);
            n = len < (unsigned)cap ? len : (size_t)cap;
            if (a && n) memcpy(buf, a, n);
            return (int32_t)n;
        }
    }
#else
    (void)which;
#endif
    n = strlen(v);
    if (n > (size_t)cap) n = (size_t)cap;
    memcpy(buf, v, n);
    return (int32_t)n;
}

// SHA-1 of len bytes into out (20 bytes), for the WebSocket handshake: 0, or -1 without OpenSSL
int32_t vlang_tls_sha1(const void *data, int32_t len, void *out)
{
#ifdef VLANG_HAVE_SSL
    SHA1(data, (size_t)len, out);
    return 0;
#else
    (void)data; (void)len; (void)out;
    return -1;
#endif
}

// len random bytes from a cryptographic source into out: 0, or -1
int32_t vlang_tls_random(void *out, int32_t len)
{
#ifdef VLANG_HAVE_SSL
    if (RAND_bytes(out, len) == 1) return 0;
#endif
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return -1;
    size_t n = fread(out, 1, (size_t)len, f);
    fclose(f);
    return n == (size_t)len ? 0 : -1;
}

// Read and write timeouts in ms from now on; 0 waits as long as it takes
void vlang_tls_set_timeout(void *h, int32_t timeout_ms)
{
    vlang_stream *s = h;
    if (!s) return;
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

// The socket, for poll
int32_t vlang_tls_fd(void *h)
{
    vlang_stream *s = h;
    return s ? s->fd : -1;
}

// Sends close_notify (TLS), closes the socket and frees the stream
void vlang_tls_close(void *h)
{
    vlang_stream *s = h;
    if (!s) return;
#ifdef VLANG_HAVE_SSL
    if (s->ssl) {
        SSL_shutdown(s->ssl);
        SSL_free(s->ssl);
    }
    if (s->own_ctx && s->ctx) SSL_CTX_free(s->ctx);
#endif
    close(s->fd);
    free(s);
}
