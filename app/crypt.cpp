// Hashes, signatures and encodings, on Windows' CNG (bcrypt).

// SHA-256 of the parts one after another, or with `key` their HMAC-SHA256.
static bool sha256_parts(const void *const *parts, const size_t *lens, i32 n, u8 out[32], const void *key = 0,
                         size_t key_len = 0)
{
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_HASH_HANDLE h = 0;
    bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, 0,
                                                         key ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0)) &&
              BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, 0, 0, (PUCHAR)key, (ULONG)key_len, 0));
    for (i32 i = 0; ok && i < n; i++) ok = BCRYPT_SUCCESS(BCryptHashData(h, (PUCHAR)parts[i], (ULONG)lens[i], 0));
    ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(h, out, 32, 0));
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// SHA-256 of `data`, or with `key` its HMAC-SHA256.
static bool sha256(const void *data, size_t n, u8 out[32], const void *key = 0, size_t key_len = 0)
{
    return sha256_parts(&data, &n, 1, out, key, key_len);
}

// `n` bytes as 2 * n lowercase hex digits.
static void hex_of(const u8 *b, i32 n, char *out)
{
    static const char digits[] = "0123456789abcdef";
    for (i32 i = 0; i < n; i++) {
        out[i * 2] = digits[b[i] >> 4];
        out[i * 2 + 1] = digits[b[i] & 15];
    }
    out[n * 2] = 0;
}

// Exactly 2 * n hex digits into n bytes.
static bool unhex(const char *hex, u8 *out, i32 n)
{
    if ((i32)strlen(hex) != n * 2) return false;
    for (i32 i = 0; i < n * 2; i++) {
        char c = hex[i];
        i32 v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return false;
        if (i & 1) out[i / 2] |= (u8)v;
        else out[i / 2] = (u8)(v << 4);
    }
    return true;
}

// The ECDSA P-256 signature (64 bytes) over the SHA-256 of `text`, against the public key (x then y).
static bool p256_verify(const char *text, const u8 sig[64], const u8 key[64])
{
    u8 digest[32];
    if (!sha256(text, strlen(text), digest)) return false;
    struct { BCRYPT_ECCKEY_BLOB head; u8 xy[64]; } blob = {{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32}, {}};
    memcpy(blob.xy, key, 64);
    BCRYPT_ALG_HANDLE alg = 0;
    BCRYPT_KEY_HANDLE k = 0;
    bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, 0, 0)) &&
              BCRYPT_SUCCESS(BCryptImportKeyPair(alg, 0, BCRYPT_ECCPUBLIC_BLOB, &k, (PUCHAR)&blob, sizeof blob, 0)) &&
              BCRYPT_SUCCESS(BCryptVerifySignature(k, 0, digest, 32, (PUCHAR)sig, 64, 0));
    if (k) BCryptDestroyKey(k);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}
