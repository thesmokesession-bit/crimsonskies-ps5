#pragma once

#include <stddef.h>

/* SHA-256 of the file at path as lowercase hex (65 bytes), with its size in
 * *size.  Returns 0 when the file cannot be read. */
int ps5_update_file_sha256(const char *path, char hex[65], long *size);

/* 1 when signature is the embedded update key's Ed25519 signature over the
 * SHA-256 digest of the file at path. */
int ps5_update_signature_valid(const char *path, const unsigned char *signature,
                               size_t signature_size);
