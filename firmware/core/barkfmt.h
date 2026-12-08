// Bark (iOS push app) messages and its push encryption: the notification
// fields as JSON, encrypted with AES-CBC + PKCS7 and sent as base64
// "ciphertext" with the 16-character "iv" (matches Bark's CiphertextProcessor:
// key and IV are taken as their UTF-8 bytes). Pure C; the AES block cipher is
// passed in (mbedtls on the board, a reference AES in the host test).
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "fwdfmt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Notification JSON: title, body, group, and for a login code: copy,
// autoCopy and level timeSensitive.
char *bark_json(const fwd_item_t *m);

// Encrypts one 16-byte block in place with the key the callback holds.
typedef void (*bark_block_fn)(void *ctx, unsigned char block[16]);

// AES-CBC with PKCS7 padding over `plain`, IV = the 16 bytes of `iv`;
// returns the base64 ciphertext (caller frees), or NULL if out of memory.
char *bark_encrypt_cbc(const char *plain, const char iv[16], bark_block_fn enc, void *ctx);

// Form body "ciphertext=<urlencoded>&iv=<iv>" (caller frees).
char *bark_form(const char *ciphertext_b64, const char iv[16]);

#ifdef __cplusplus
}
#endif
