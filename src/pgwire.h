#ifndef TUPLEPHANT_PGWIRE_H
#define TUPLEPHANT_PGWIRE_H
#include "transport.h"
#include "tuplephant.h"
char *packet(Wire *wire, size_t *size);
bool prepare_scram(const char *writer, const char *reader);
bool scram_login(Wire *wire, FILE *out, const char *user);
unsigned pg_type(Type type);
bool binary_value(Value *v, unsigned oid, const char *bytes, unsigned len);
typedef struct Protocol Protocol;
void short_int(FILE *out, uint16_t n);
void number(FILE *out, uint32_t n);
void string(FILE *out, const char *s);
void message(FILE *out, char type, uint32_t size);
void error_response(FILE *out, const char *code, const char *text);
void pg_fields(FILE *out, int n, const char **names, Type *types, const bool *formats);
void pg_row(FILE *out, char tag, int n, const Value *values, const bool *formats);
Protocol *new_protocol(void);
void end_protocol(Protocol *state);
void sync_protocol(DB *db, FILE *out, Protocol *state, bool failed);
void forget_unnamed(Protocol *state);
bool extended(DB *db, FILE *out, Protocol *state, char tag, char *data, size_t len);
#endif
