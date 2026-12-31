#ifndef TUPLEPHANT_TRANSPORT_H
#define TUPLEPHANT_TRANSPORT_H
#include <openssl/ssl.h>
#include <stdbool.h>
#include <stdio.h>
typedef struct Wire {
    int socket, control;
    unsigned int secret;
    SSL_CTX *context;
    SSL *tls;
} Wire;
SSL_CTX *tls_context(void);
bool secure_channel(Wire *wire, bool direct);
bool receive(Wire *wire, void *data, size_t len);
FILE *wire_output(Wire *wire);
void close_channel(Wire *wire);
#endif
