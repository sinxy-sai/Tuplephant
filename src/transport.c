#define _GNU_SOURCE
#include "transport.h"
#include <errno.h>
#include <limits.h>
#include <openssl/err.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int select_protocol(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                           const unsigned char *in, unsigned int len, void *arg) {
    (void)ssl;
    (void)arg;
    static const unsigned char protocol[] = "\x0apostgresql";
    unsigned char *selected = NULL;
    if (SSL_select_next_proto(&selected, outlen, protocol, sizeof protocol - 1, in, len) !=
        OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}
static int no_prompt(char *buf, int size, int rwflag, void *user) {
    (void)buf;
    (void)size;
    (void)rwflag;
    (void)user;
    return 0;
}
SSL_CTX *tls_context(void) {
    const char *cert = getenv("TUPLEPHANT_TLS_CERT"), *key = getenv("TUPLEPHANT_TLS_KEY");
    const char *ca = getenv("TUPLEPHANT_TLS_CA");
    if (!key || !cert) {
        fprintf(stderr, "TCP requires TUPLEPHANT_TLS_CERT and TUPLEPHANT_TLS_KEY\n");
        return NULL;
    }
    struct stat st;
    if (stat(key, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) {
        fprintf(stderr, "Use a private TLS key owned by this user (mode 0600)\n");
        return NULL;
    }
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx)
        return NULL;
    SSL_CTX_set_default_passwd_cb(ctx, no_prompt);
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_set_alpn_select_cb(ctx, select_protocol, NULL);
    if (!SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) ||
        SSL_CTX_use_certificate_chain_file(ctx, cert) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1 ||
        (ca && SSL_CTX_load_verify_locations(ctx, ca, NULL) != 1)) {
        fprintf(stderr, "Cannot initialize TLS identity or CA\n");
        ERR_print_errors_fp(stderr);
        SSL_CTX_free(ctx);
        return NULL;
    }
    if (ca)
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
    return ctx;
}
bool secure_channel(Wire *wire, bool direct) {
    if (!wire->context || wire->tls)
        return false;
    wire->tls = SSL_new(wire->context);
    if (!wire->tls || SSL_set_fd(wire->tls, wire->socket) != 1 || SSL_accept(wire->tls) != 1)
        return false;
    if (direct) {
        const unsigned char *selected;
        unsigned len;
        SSL_get0_alpn_selected(wire->tls, &selected, &len);
        if (len != 10 || memcmp(selected, "postgresql", 10))
            return false;
    }
    return true;
}
bool receive(Wire *wire, void *data, size_t len) {
    while (len) {
        ssize_t n;
        if (wire->tls) {
            ERR_clear_error();
            n = SSL_read(wire->tls, data, len > INT_MAX ? INT_MAX : (int)len);
            if (n <= 0) {
                int err = SSL_get_error(wire->tls, n);
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                    continue;
                return false;
            }
        } else {
            n = read(wire->socket, data, len);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return false;
        }
        data = (char *)data + n;
        len -= n;
    }
    return true;
}
static ssize_t send_bytes(void *ctx, const char *data, size_t len) {
    Wire *wire = ctx;
    size_t pos = 0;
    while (pos < len) {
        ssize_t n;
        if (wire->tls) {
            ERR_clear_error();
            n = SSL_write(wire->tls, data + pos, len - pos > INT_MAX ? INT_MAX : (int)(len - pos));
            if (n <= 0) {
                int err = SSL_get_error(wire->tls, n);
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                    continue;
                return 0;
            }
        } else {
            n = write(wire->socket, data + pos, len - pos);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return 0;
        }
        pos += n;
    }
    return pos;
}
FILE *wire_output(Wire *wire) {
    return fopencookie(wire, "w", (cookie_io_functions_t){.write = send_bytes});
}
void close_channel(Wire *wire) {
    if (wire->tls) {
        if (SSL_is_init_finished(wire->tls))
            SSL_shutdown(wire->tls);
        SSL_free(wire->tls);
    }
    close(wire->socket);
}
