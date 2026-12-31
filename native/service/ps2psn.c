#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps2psn.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <openssl/evp.h>

/* ---- constants ------------------------------------------------------------ */

#define PKG_HDR_LEN 0xC0u
#define PKG_MAGIC 0x7f504b47u /* "\x7fPKG" (big endian) */
#define PS2_CLASSIC_SEG 0x4000u
#define PS2_CLASSIC_CHILD 0x20u

/* PS3 retail package payload key (public, documented for PS3 .pkg files) */
static const unsigned char PKG_AES_KEY[16] = {0x2E, 0x7B, 0x71, 0xD7, 0xC9, 0xC9, 0xA1, 0x4E,
                                              0xA3, 0x22, 0x1F, 0x18, 0x88, 0x28, 0xB8, 0xF8};
/* PS2 Classic key derivation keys (flatz' algorithm, published 2013) */
static const unsigned char PS2_KEY_CEX_DATA[16] = {0x10, 0x17, 0x82, 0x34, 0x63, 0xF4, 0x68, 0xC1,
                                                   0xAA, 0x41, 0xD7, 0x00, 0xB1, 0x40, 0xF2, 0x57};

#define RAP_INITIAL_KEY_BYTES 0x86, 0x9F, 0x77, 0x45, 0xC1, 0x3F, 0xD8, 0x90, 0xCC, 0xF2, 0x91, 0x88, 0xE3, 0xCC, 0x3E, 0xDF
static const unsigned char RAP_INITIAL_KEY[16] = {RAP_INITIAL_KEY_BYTES};
static const unsigned char RAP_PBOX[16] = {0x0C, 0x03, 0x06, 0x04, 0x01, 0x0B, 0x0F, 0x08,
                                           0x02, 0x07, 0x00, 0x05, 0x0A, 0x0E, 0x0D, 0x09};
static const unsigned char RAP_E1[16] = {0xA9, 0x3E, 0x1F, 0xD6, 0x7C, 0x55, 0xA3, 0x29,
                                         0xB7, 0x5F, 0xDD, 0xA6, 0x2A, 0x95, 0xC7, 0xA5};
static const unsigned char RAP_E2[16] = {0x67, 0xD4, 0x5D, 0xA3, 0x29, 0x6D, 0x00, 0x6A,
                                         0x4E, 0x7C, 0x53, 0x7B, 0xF5, 0x53, 0x8C, 0x74};

/* ---- small helpers -------------------------------------------------------- */

static uint32_t rd32(const unsigned char* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t rd64(const unsigned char* p) { return ((uint64_t)rd32(p) << 32) | (uint64_t)rd32(p + 4); }
static void wr64(unsigned char* p, uint64_t v) {
    for (int i = 7; i >= 0; i--) { p[i] = (unsigned char)(v & 0xff); v >>= 8; }
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
/* 32 hex chars -> 16 bytes */
static int parse_hex16(const char* s, unsigned char out[16]) {
    if (!s) return -1;
    while (*s == ' ' || *s == '\t') s++;
    for (int i = 0; i < 16; i++) {
        int hi = hexval((unsigned char)s[i * 2]), lo = hexval((unsigned char)s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

/* RAP -> klicensee (reversible transform published for PS3 activation data) */
static void rap_to_klicensee(const unsigned char rap[16], unsigned char klic[16]) {
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    unsigned char key[16];
    int outl = 0;
    if (!c) { memcpy(klic, rap, 16); return; }
    EVP_DecryptInit_ex(c, EVP_aes_128_ecb(), NULL, RAP_INITIAL_KEY, NULL);
    EVP_CIPHER_CTX_set_padding(c, 0);
    EVP_DecryptUpdate(c, key, &outl, rap, 16);
    EVP_CIPHER_CTX_free(c);
    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < 16; i++) {
            int p = RAP_PBOX[i];
            key[p] ^= RAP_E1[p];
        }
        for (int i = 15; i >= 1; i--) {
            int p = RAP_PBOX[i], pp = RAP_PBOX[i - 1];
            key[p] ^= key[pp];
        }
        int o = 0;
        for (int i = 0; i < 16; i++) {
            int p = RAP_PBOX[i];
            unsigned char kc = (unsigned char)(key[p] - o);
            unsigned char ec2 = RAP_E2[p];
            if (o != 1 || kc != 0xFF) {
                o = kc < ec2 ? 1 : 0;
                key[p] = (unsigned char)(kc - ec2);
            } else if (kc == 0xFF) {
                key[p] = (unsigned char)(kc - ec2);
            } else {
                key[p] = kc;
            }
        }
    }
    memcpy(klic, key, 16);
}

/* AES-128-CTR counter block: 128-bit big-endian RIV + block index */
static void ctr_iv(const unsigned char riv[16], uint64_t block, unsigned char iv[16]) {
    uint64_t hi = rd64(riv), lo = rd64(riv + 8);
    uint64_t nlo = lo + block;
    if (nlo < lo) hi++;
    wr64(iv, hi);
    wr64(iv + 8, nlo);
}

/* ---- PKG (AES-128-CTR payload) random access reader ------------------------ */

#define PKG_CHUNK 0x10000u

typedef struct {
    FILE* f;
    unsigned char riv[16];
    long long data_off;
    unsigned char* tmp; /* PKG_CHUNK + 32 */
    EVP_CIPHER_CTX* ctr;
} pkgsrc_t;

static int pkg_read_at(pkgsrc_t* s, long long off, unsigned char* out, size_t len) {
    while (len > 0) {
        size_t take = len > PKG_CHUNK ? PKG_CHUNK : len;
        size_t skip = (size_t)(off & 15);
        uint64_t block = (uint64_t)(off >> 4);
        size_t need = (skip + take + 15) & ~(size_t)15;
        if (need > PKG_CHUNK + 32) return -1;
        if (fseeko(s->f, (off_t)(s->data_off + (long long)(block << 4)), SEEK_SET) != 0) return -1;
        if (fread(s->tmp, 1, need, s->f) != need) return -1;
        unsigned char iv[16];
        ctr_iv(s->riv, block, iv);
        if (EVP_DecryptInit_ex(s->ctr, EVP_aes_128_ctr(), NULL, PKG_AES_KEY, iv) != 1) return -1;
        int outl = 0;
        if (EVP_DecryptUpdate(s->ctr, s->tmp, &outl, s->tmp, (int)need) != 1) return -1;
        memcpy(out, s->tmp + skip, take);
        out += take;
        off += (long long)take;
        len -= take;
    }
    return 0;
}

static int ends_with_ci(const char* s, const char* suf) {
    size_t n = strlen(s), m = strlen(suf);
    if (m > n) return 0;
    return strcasecmp(s + n - m, suf) == 0;
}

/* ---- conversion ----------------------------------------------------------- */

int psn_classic_convert(const char* pkg_path, const char* klic_hex, const char* out_stem, char* out_path, size_t outcap,
                        char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (out_path && outcap) out_path[0] = 0;
    if (!pkg_path || !out_stem || !out_path) {
        snprintf(err, errcap, "psn: bad arguments");
        return -1;
    }
    unsigned char rap[16], klic[16];
    if (parse_hex16(klic_hex, rap) != 0) {
        snprintf(err, errcap, "psn: no klicensee (RAP key) in the catalogue entry");
        return -1;
    }
    /* the database publishes the 16-byte RAP; the content key is derived from it */
    rap_to_klicensee(rap, klic);

    pkgsrc_t src;
    memset(&src, 0, sizeof src);
    src.tmp = malloc(PKG_CHUNK + 32);
    src.ctr = EVP_CIPHER_CTX_new();
    src.f = fopen(pkg_path, "rb");
    unsigned char* chunk = NULL;
    EVP_CIPHER_CTX* cbc = NULL;
    unsigned char* outbuf = NULL;
    int rc = -1;
    FILE* fo = NULL;
    char tmpname[1200] = "";

    if (!src.tmp || !src.ctr || !src.f) {
        snprintf(err, errcap, "psn: cannot open the package");
        goto done;
    }
    unsigned char hdr[PKG_HDR_LEN];
    if (fread(hdr, 1, PKG_HDR_LEN, src.f) != PKG_HDR_LEN) {
        snprintf(err, errcap, "psn: package is too short");
        goto done;
    }
    if (rd32(hdr) != PKG_MAGIC) {
        snprintf(err, errcap, "psn: not a PS3 package (no .PKG header)");
        goto done;
    }
    unsigned pkg_type = (unsigned)(((unsigned)hdr[6] << 8) | hdr[7]);
    if (pkg_type != 1) {
        snprintf(err, errcap, "psn: not a PS3 package (type %u)", pkg_type);
        goto done;
    }
    long long data_off = (long long)rd64(hdr + 0x20);
    long long data_size = (long long)rd64(hdr + 0x28);
    uint32_t item_count = rd32(hdr + 0x14);
    memcpy(src.riv, hdr + 0x70, 16);
    src.data_off = data_off;
    if (item_count == 0 || item_count > 4096) {
        snprintf(err, errcap, "psn: bad package table (%u entries)", item_count);
        goto done;
    }
    fseeko(src.f, 0, SEEK_END);
    long long fsize = (long long)ftello(src.f);
    if (data_off < PKG_HDR_LEN || data_size <= 0 || data_off + data_size > fsize + 16) {
        snprintf(err, errcap, "psn: truncated package");
        goto done;
    }

    /* item table: 0x20 bytes each at the start of the data region */
    long long enc_off = -1;
    unsigned char* table = malloc((size_t)item_count * 0x20);
    char* names = calloc((size_t)item_count, 260);
    if (!table || !names) {
        free(table);
        free(names);
        snprintf(err, errcap, "psn: out of memory");
        goto done;
    }
    if (pkg_read_at(&src, 0, table, (size_t)item_count * 0x20) != 0) {
        free(table);
        free(names);
        snprintf(err, errcap, "psn: cannot decrypt the package table");
        goto done;
    }
    for (uint32_t i = 0; i < item_count && enc_off < 0; i++) {
        const unsigned char* e = table + (size_t)i * 0x20;
        uint32_t name_off = rd32(e + 0), name_size = rd32(e + 4);
        long long file_off = (long long)rd64(e + 8);
        long long file_size = (long long)rd64(e + 16);
        unsigned type = rd32(e + 24) & 0xff;
        if (type != 3 || name_size < 4 || name_size > 259) continue;
        if (pkg_read_at(&src, (long long)name_off, (unsigned char*)(names + (size_t)i * 260), name_size) != 0) continue;
        char* nm = names + (size_t)i * 260;
        nm[name_size] = 0;
        if (!ends_with_ci(nm, "ISO.BIN.ENC")) continue;
        if (file_off < 0 || file_size < (long long)PS2_CLASSIC_SEG || file_off + file_size > data_size) continue;
        enc_off = file_off;
    }
    free(table);
    if (enc_off < 0) {
        free(names);
        snprintf(err, errcap, "psn: the package has no PS2 disc image (USRDIR/ISO.BIN.ENC)");
        goto done;
    }
    free(names);


    /* ---- read the ISO.BIN.ENC header through the package stream ---------- */
    unsigned char ph[256];
    if (pkg_read_at(&src, enc_off, ph, sizeof ph) != 0) {
        snprintf(err, errcap, "psn: cannot read the disc image header");
        goto done;
    }
    if (ph[0] != 'P' || ph[1] != 'S' || ph[2] != '2' || ph[3] != 0) {
        snprintf(err, errcap, "psn: unexpected disc image header");
        goto done;
    }
    unsigned seg_size = rd32(ph + 0x84);
    long long iso_total = (long long)rd64(ph + 0x88);
    if (seg_size != PS2_CLASSIC_SEG || iso_total < (long long)seg_size) {
        snprintf(err, errcap, "psn: unsupported disc image layout");
        goto done;
    }
    long long real_size = iso_total - (long long)PS2_CLASSIC_SEG; /* strip the LIMG trailer */
    if (real_size <= 0 || real_size > (long long)6 * 1024 * 1024 * 1024LL) {
        snprintf(err, errcap, "psn: bad disc image size");
        goto done;
    }


    /* ---- keys: data key = AES-128-CBC-encrypt(klicensee) with IV 0 -------- */
    unsigned char data_key[16];
    {
        EVP_CIPHER_CTX* kc = EVP_CIPHER_CTX_new();
        unsigned char iv0[16] = {0};
        int outl = 0;
        if (!kc) {
            snprintf(err, errcap, "psn: crypto init failed");
            goto done;
        }
        EVP_EncryptInit_ex(kc, EVP_aes_128_cbc(), NULL, PS2_KEY_CEX_DATA, iv0);
        EVP_CIPHER_CTX_set_padding(kc, 0);
        EVP_EncryptUpdate(kc, data_key, &outl, klic, 16);
        EVP_CIPHER_CTX_free(kc);
        if (outl != 16) {
            snprintf(err, errcap, "psn: key derivation failed");
            goto done;
        }
    }

    /* ---- stream: header, then [meta, data] groups ------------------------- */
    snprintf(tmpname, sizeof tmpname, "%s.psnpart", out_stem);
    unlink(tmpname);
    fo = fopen(tmpname, "wb");
    if (!fo) {
        snprintf(err, errcap, "psn: cannot create the disc image file");
        goto done;
    }
    const size_t seg = PS2_CLASSIC_SEG;
    const size_t children = seg / PS2_CLASSIC_CHILD; /* 512 -> 8 MiB data per group */
    const size_t group_bytes = seg * children;
    chunk = malloc(group_bytes);
    outbuf = malloc(group_bytes);
    cbc = EVP_CIPHER_CTX_new();
    if (!chunk || !outbuf || !cbc) {
        snprintf(err, errcap, "psn: out of memory");
        goto done;
    }
    EVP_DecryptInit_ex(cbc, EVP_aes_128_cbc(), NULL, data_key, NULL);
    EVP_CIPHER_CTX_set_padding(cbc, 0);

    long long stream_off = enc_off + (long long)seg; /* skip the 0x4000 container header */
    long long left = iso_total;
    long long written = 0;
    while (left > 0) {
        /* this group's meta block (hashes) is skipped */
        stream_off += (long long)seg;
        long long chunk_len = left > (long long)group_bytes ? (long long)group_bytes : left;
        if (pkg_read_at(&src, stream_off, chunk, (size_t)chunk_len) != 0) {
            snprintf(err, errcap, "psn: package data ended early");
            goto done;
        }
        stream_off += chunk_len;
        size_t nseg = (size_t)((chunk_len + (long long)seg - 1) / (long long)seg);
        for (size_t i = 0; i < nseg; i++) {
            size_t clen = seg;
            if ((long long)(i + 1) * (long long)seg > chunk_len) clen = (size_t)(chunk_len - (long long)i * (long long)seg);
            int outl = 0;
            unsigned char iv0[16] = {0};
            if (EVP_DecryptInit_ex(cbc, NULL, NULL, NULL, iv0) != 1 ||
                EVP_DecryptUpdate(cbc, outbuf + i * seg, &outl, chunk + i * seg, (int)clen) != 1) {
                snprintf(err, errcap, "psn: disc image decryption failed");
                goto done;
            }
        }
        if (fwrite(outbuf, 1, (size_t)chunk_len, fo) != (size_t)chunk_len) {
            snprintf(err, errcap, "psn: cannot write the disc image (storage full?)");
            goto done;
        }
        written += chunk_len;
        left -= chunk_len;
    }
    if (fclose(fo) != 0) {
        fo = NULL;
        snprintf(err, errcap, "psn: cannot finish the disc image (storage full?)");
        goto done;
    }
    fo = NULL;
    if (written != iso_total) {
        snprintf(err, errcap, "psn: disc image is incomplete (%lld of %lld bytes)", written, iso_total);
        goto done;
    }

    /* ---- strip the LIMG trailer and pick the extension -------------------- */
    {
        FILE* fr = fopen(tmpname, "rb");
        unsigned char tail[8] = {0}, head[16] = {0};
        int limg = 0;
        if (fr) {
            if (fseeko(fr, (off_t)real_size, SEEK_SET) == 0 && fread(tail, 1, 4, fr) == 4)
                limg = (memcmp(tail, "LIMG", 4) == 0);
            fseeko(fr, 0, SEEK_SET);
            if (fread(head, 1, 16, fr) != 16) head[0] = 0;
            fclose(fr);
        }
        long long final_size = limg ? real_size : iso_total;
        /* raw 2352-byte CD image: sector 0 carries the CD sync pattern */
        int raw_cd = (head[0] == 0x00 && head[1] == 0xFF && head[2] == 0xFF && head[3] == 0xFF && head[10] == 0xFF &&
                      head[11] == 0x00);
        int dvd = (((final_size % 2048) == 0) && !raw_cd) || (head[1] == 'C' && head[2] == 'D' && head[3] == '0');
        const char* ext = dvd ? ".iso" : ".bin";
        if (!strcmp(ext, ".bin") && (final_size % 2352) != 0 && (final_size % 2048) == 0) ext = ".iso";
        if (truncate(tmpname, (off_t)final_size) != 0) {
            snprintf(err, errcap, "psn: cannot trim the disc image");
            goto done;
        }
        snprintf(out_path, outcap, "%s%s", out_stem, ext);
        unlink(out_path);
        if (rename(tmpname, out_path) != 0) {
            snprintf(err, errcap, "psn: cannot place the disc image in the games folder (%d)", errno);
            goto done;
        }
        tmpname[0] = 0;
    }
    rc = 0;

done:
    if (fo) fclose(fo);
    if (tmpname[0]) unlink(tmpname);
    if (chunk) free(chunk);
    if (outbuf) free(outbuf);
    if (cbc) EVP_CIPHER_CTX_free(cbc);
    if (src.f) fclose(src.f);
    if (src.ctr) EVP_CIPHER_CTX_free(src.ctr);
    if (src.tmp) free(src.tmp);
    if (rc != 0 && out_path && outcap) out_path[0] = 0;
    return rc;
}
