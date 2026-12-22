/* hash.h - 自带 SHA256 / MD5 / Base64，避免依赖 libcrypto 头文件 */
#ifndef QM_HASH_H
#define QM_HASH_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    size_t buflen;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, size_t len);
void sha256_final(sha256_ctx *c, unsigned char out[32]);
/* 输出 64 字节十六进制小写 + '\0'，out 至少 65 字节 */
void sha256_hex(const void *data, size_t len, char out[65]);

typedef struct {
    uint32_t h[4];
    uint64_t len;
    unsigned char buf[64];
    size_t buflen;
} md5_ctx;

void md5_init(md5_ctx *c);
void md5_update(md5_ctx *c, const void *data, size_t len);
void md5_final(md5_ctx *c, unsigned char out[16]);
void md5_hex(const void *data, size_t len, char out[33]);

typedef struct {
    uint32_t h[5];
    uint64_t len;
    unsigned char buf[64];
    size_t buflen;
} sha1_ctx;

void sha1_init(sha1_ctx *c);
void sha1_update(sha1_ctx *c, const void *data, size_t len);
void sha1_final(sha1_ctx *c, unsigned char out[20]);
void sha1_hex(const void *data, size_t len, char out[41]);

/* 返回写入长度（不含结尾 0）；out 容量不足返回 0 */
size_t base64_encode(const void *data, size_t len, char *out, size_t outcap);

void hex_encode(const unsigned char *in, size_t len, char *out);

#endif
