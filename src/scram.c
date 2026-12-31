#include "pgwire.h"
#include <arpa/inet.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>

// PostgreSQL SASL authentication (RFC 5802, RFC 7677). Role selection comes
// from the startup packet. SCRAM's user field is part of the signed transcript.
#define ROUNDS 16384
#define MAX_SASL 2048
#define KEY_BYTES 32
typedef struct {
    bool enabled;
    unsigned char stored[KEY_BYTES], server[KEY_BYTES];
    char salt[25];
} Verifier;
static Verifier writer_key, reader_key, unknown_key;

static bool digest(const unsigned char *bytes, unsigned char *result) {
    return EVP_Digest(bytes, KEY_BYTES, result, NULL, EVP_sha256(), NULL) == 1;
}
static bool mac(const unsigned char *key, const char *data, unsigned char *result) {
    return HMAC(EVP_sha256(), key, KEY_BYTES, (const unsigned char *)data, strlen(data), result,
                NULL) != NULL;
}
static bool verifier(Verifier *v, const char *password) {
    unsigned char salt[16], salted[KEY_BYTES], client[KEY_BYTES];
    if (RAND_bytes(salt, sizeof salt) != 1)
        return false;
    EVP_EncodeBlock((unsigned char *)v->salt, salt, sizeof salt);
    v->enabled = password != NULL;
    if (!password)
        return RAND_bytes(v->stored, KEY_BYTES) == 1 && RAND_bytes(v->server, KEY_BYTES) == 1;
    bool ok = PKCS5_PBKDF2_HMAC(password, -1, salt, sizeof salt, ROUNDS, EVP_sha256(), KEY_BYTES,
                                salted) == 1 &&
              mac(salted, "Client Key", client) && digest(client, v->stored) &&
              mac(salted, "Server Key", v->server);
    OPENSSL_cleanse(salted, sizeof salted);
    OPENSSL_cleanse(client, sizeof client);
    return ok;
}

bool prepare_scram(const char *writer, const char *reader) {
    return verifier(&writer_key, writer) && verifier(&reader_key, reader) &&
           verifier(&unknown_key, NULL);
}

static bool request(FILE *out, unsigned type, const char *data, size_t len) {
    message(out, 'R', 4 + len);
    number(out, type);
    return fwrite(data, 1, len, out) == len && fflush(out) == 0;
}
static size_t response(Wire *wire, char *buf) {
    char tag;
    if (!receive(wire, &tag, 1) || tag != 'p')
        return 0;
    size_t len;
    char *input = packet(wire, &len);
    if (!input)
        return 0;
    if (len > MAX_SASL)
        len = 0;
    memcpy(buf, input, len);
    buf[len] = 0;
    OPENSSL_cleanse(input, len);
    free(input);
    return len;
}

// RFC 5929 tls-server-end-point binds the proof to the actual certificate.
static bool binding(SSL *tls, const char *gs2, bool plus, char *encoded) {
    unsigned char bytes[64 + EVP_MAX_MD_SIZE];
    size_t n = strlen(gs2);
    memcpy(bytes, gs2, n);
    if (plus) {
        X509 *cert = SSL_get_certificate(tls);
        int md, pk, bits;
        uint32_t flags;
        if (!cert || X509_get_signature_info(cert, &md, &pk, &bits, &flags) != 1)
            return false;
        const EVP_MD *alg = (md == NID_md5 || md == NID_sha1 || md == NID_undef)
                                ? EVP_sha256()
                                : EVP_get_digestbynid(md);
        unsigned size;
        if (!alg || !X509_digest(cert, alg, bytes + n, &size))
            return false;
        n += size;
    }
    return EVP_EncodeBlock((unsigned char *)encoded, bytes, n) > 0;
}

static bool check_proof(const Verifier *v, const char *transcript, const char *proof) {
    unsigned char decoded[33], signature[KEY_BYTES], stored[KEY_BYTES], canonical[45];
    if (strlen(proof) != 44 || EVP_DecodeBlock(decoded, (const unsigned char *)proof, 44) != 33 ||
        EVP_EncodeBlock(canonical, decoded, KEY_BYTES) != 44 ||
        CRYPTO_memcmp(canonical, proof, 44) || !mac(v->stored, transcript, signature))
        return false;
    for (unsigned i = 0; i < KEY_BYTES; i++)
        decoded[i] ^= signature[i];
    bool ok = digest(decoded, stored) && CRYPTO_memcmp(stored, v->stored, KEY_BYTES) == 0;
    OPENSSL_cleanse(decoded, sizeof decoded);
    OPENSSL_cleanse(signature, sizeof signature);
    return ok && v->enabled;
}

bool scram_login(Wire *wire, FILE *out, const char *user) {
    static const char mechanisms[] = "SCRAM-SHA-256-PLUS\0SCRAM-SHA-256\0";
    const Verifier *v = !strcmp(user, "writer")   ? &writer_key
                        : !strcmp(user, "reader") ? &reader_key
                                                  : &unknown_key;
    if (!wire->tls || !request(out, 10, mechanisms, sizeof mechanisms))
        return false;
    char first[MAX_SASL + 1], final[MAX_SASL + 1];
    size_t len = response(wire, first);
    if (!len)
        return false;
    size_t start = strlen(first) + 1;
    if (len < start + 4)
        return false;
    bool plus = !strcmp(first, "SCRAM-SHA-256-PLUS");
    if (!plus && strcmp(first, "SCRAM-SHA-256"))
        return false;
    uint32_t n;
    memcpy(&n, first + start, 4);
    char *initial = first + start + 4;
    if (ntohl(n) != len - start - 4 || strlen(initial) != ntohl(n))
        return false;
    // Reject 'y' (client supports binding but did not see our PLUS offer).
    const char *gs2 = plus ? "p=tls-server-end-point,," : "n,,";
    if (strncmp(initial, gs2, strlen(gs2)))
        return false;
    char *bare = initial + strlen(gs2);
    if (strncmp(bare, "n=", 2))
        return false;
    char *nonce = strchr(bare, ',');
    if (!nonce || strncmp(nonce, ",r=", 3))
        return false;
    nonce += 3;
    if (!*nonce || strlen(nonce) > 256)
        return false;
    for (const char *p = nonce; *p; p++)
        if (*p < 0x21 || *p > 0x7e || *p == ',')
            return false;
    unsigned char random[18], suffix[25];
    if (RAND_bytes(random, sizeof random) != 1 ||
        EVP_EncodeBlock(suffix, random, sizeof random) != 24)
        return false;
    char challenge[384], encoded[192], expected[512];
    int size =
        snprintf(challenge, sizeof challenge, "r=%s%s,s=%s,i=%d", nonce, suffix, v->salt, ROUNDS);
    if (size < 0 || (size_t)size >= sizeof challenge || !binding(wire->tls, gs2, plus, encoded) ||
        !request(out, 11, challenge, size))
        return false;
    size = snprintf(expected, sizeof expected, "c=%s,r=%s%s", encoded, nonce, suffix);
    if (size < 0 || (size_t)size >= sizeof expected)
        return false;
    len = response(wire, final);
    if (len != (size_t)size + 3 + 44 || strlen(final) != len || memcmp(final, expected, size) ||
        memcmp(final + size, ",p=", 3))
        return false;
    char transcript[MAX_SASL + sizeof challenge + sizeof expected + 3];
    int used = snprintf(transcript, sizeof transcript, "%s,%s,%s", bare, challenge, expected);
    if (used < 0 || (size_t)used >= sizeof transcript ||
        !check_proof(v, transcript, final + size + 3))
        return false;
    unsigned char signature[KEY_BYTES];
    char last[47] = "v=";
    if (!mac(v->server, transcript, signature))
        return false;
    EVP_EncodeBlock((unsigned char *)last + 2, signature, sizeof signature);
    return request(out, 12, last, 46);
}
