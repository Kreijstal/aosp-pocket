// SPDX-License-Identifier: GPL-3.0-only
//
// Self-contained parser for /data/misc/keystore/pocket-teesim.json:
//   - bootInfo: verifiedBootState, deviceLocked, optional hex verifiedBootKey /
//     verifiedBootHash (falling back to canonical 32-byte non-zero digests).
//   - profiles[].keyboxB64: optional owner-supplied Android keybox.xml encoded
//     in base64, containing PEM EC and/or RSA private keys and X.509 certificate
//     chains. PKCS#8 PRIVATE KEY blocks are unwrapped to SEC1 / PKCS#1 DER to
//     match AOSP's libsoft_attestation_cert format.
//
// Header-only, zero STL / RTTI / exceptions so it compiles cleanly into both
// libpocket_teesim_api32.so (-nostdlib++) and host unit tests.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

namespace pocket_teesim {

constexpr size_t kBootBlobLength = 32;
constexpr size_t kMaxKeyDer = 4096;
constexpr size_t kMaxCertDer = 4096;
constexpr size_t kMaxCertChain = 8;
constexpr size_t kMaxXmlBytes = 96 * 1024;

// Keymaster algorithm constants (keymaster_algorithm_t).
constexpr int32_t kAlgRsa = 1;
constexpr int32_t kAlgEc = 3;

struct KeyboxSlot {
    bool valid;
    uint8_t key_der[kMaxKeyDer];
    size_t key_len;
    uint8_t cert_der[kMaxCertChain][kMaxCertDer];
    size_t cert_len[kMaxCertChain];
    size_t cert_count;
};

struct Config {
    uint8_t boot_key[kBootBlobLength];
    uint8_t boot_hash[kBootBlobLength];
    int32_t boot_state;
    bool device_locked;
    KeyboxSlot rsa;
    KeyboxSlot ec;
};

inline void initDefaults(Config* cfg) {
    static const uint8_t kDefaultBootKey[kBootBlobLength] = {
        0x50, 0x4f, 0x43, 0x4b, 0x45, 0x54, 0x2d, 0x41,
        0x56, 0x42, 0x2d, 0x56, 0x42, 0x4d, 0x45, 0x54,
        0x41, 0x2d, 0x4b, 0x45, 0x59, 0x2d, 0x30, 0x30,
        0x30, 0x31, 0x2d, 0x50, 0x4f, 0x43, 0x4b, 0x45,
    };
    static const uint8_t kDefaultBootHash[kBootBlobLength] = {
        0x50, 0x4f, 0x43, 0x4b, 0x45, 0x54, 0x2d, 0x56,
        0x42, 0x4d, 0x45, 0x54, 0x41, 0x2d, 0x44, 0x49,
        0x47, 0x45, 0x53, 0x54, 0x2d, 0x30, 0x30, 0x30,
        0x31, 0x2d, 0x50, 0x4f, 0x43, 0x4b, 0x45, 0x54,
    };
    memset(cfg, 0, sizeof(*cfg));
    memcpy(cfg->boot_key, kDefaultBootKey, kBootBlobLength);
    memcpy(cfg->boot_hash, kDefaultBootHash, kBootBlobLength);
    cfg->boot_state = 0;  // KM_VERIFIED_BOOT_VERIFIED
    cfg->device_locked = true;
}

inline int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline int base64Value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

inline bool base64Decode(const char* src, size_t src_len, uint8_t* dst, size_t dst_cap,
                         size_t* out_len) {
    size_t out = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < src_len; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') break;
        int v = base64Value(c);
        if (v < 0) return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out >= dst_cap) return false;
            dst[out++] = static_cast<uint8_t>((acc >> bits) & 0xffu);
        }
    }
    *out_len = out;
    return out > 0;
}

inline const char* findInRange(const char* begin, const char* end, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || static_cast<size_t>(end - begin) < nlen) return nullptr;
    const char* limit = end - nlen;
    for (const char* p = begin; p <= limit; ++p) {
        if (memcmp(p, needle, nlen) == 0) return p;
    }
    return nullptr;
}

inline bool readJsonInteger(const char* begin, const char* end, const char* key, long* out) {
    const char* at = findInRange(begin, end, key);
    if (!at) return false;
    at += strlen(key);
    while (at < end && *at != ':') ++at;
    if (at >= end) return false;
    ++at;
    while (at < end && (*at == ' ' || *at == '\t')) ++at;
    if (at >= end) return false;
    char buf[32];
    size_t i = 0;
    if (*at == '-' && i + 1 < sizeof(buf)) buf[i++] = *at++;
    while (at < end && *at >= '0' && *at <= '9' && i + 1 < sizeof(buf)) buf[i++] = *at++;
    if (i == 0 || (i == 1 && buf[0] == '-')) return false;
    buf[i] = '\0';
    char* endp = nullptr;
    long value = strtol(buf, &endp, 10);
    if (endp == buf) return false;
    *out = value;
    return true;
}

inline bool readJsonBoolean(const char* begin, const char* end, const char* key, bool* out) {
    const char* at = findInRange(begin, end, key);
    if (!at) return false;
    at += strlen(key);
    while (at < end && *at != ':') ++at;
    if (at >= end) return false;
    ++at;
    while (at < end && (*at == ' ' || *at == '\t')) ++at;
    if (end - at >= 4 && memcmp(at, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (end - at >= 5 && memcmp(at, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

inline bool readJsonString(const char* begin, const char* end, const char* key,
                           const char** val_begin, const char** val_end) {
    const char* at = findInRange(begin, end, key);
    if (!at) return false;
    at += strlen(key);
    while (at < end && *at != ':') ++at;
    if (at >= end) return false;
    ++at;
    while (at < end && (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n')) ++at;
    if (at >= end || *at != '"') return false;
    ++at;
    const char* start = at;
    while (at < end && *at != '"') {
        if (*at == '\\' && at + 1 < end) at += 2;
        else ++at;
    }
    if (at >= end) return false;
    *val_begin = start;
    *val_end = at;
    return true;
}

inline bool decodeHex32(const char* begin, const char* end, uint8_t out[kBootBlobLength]) {
    if (static_cast<size_t>(end - begin) != kBootBlobLength * 2) return false;
    uint8_t tmp[kBootBlobLength];
    for (size_t i = 0; i < kBootBlobLength; ++i) {
        int hi = hexNibble(begin[2 * i]);
        int lo = hexNibble(begin[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        tmp[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    memcpy(out, tmp, kBootBlobLength);
    return true;
}

// Parse ASN.1 DER TLV header; advances *pos past tag+length, sets *val_len.
inline bool derReadTlv(const uint8_t* data, size_t len, size_t* pos, uint8_t expected_tag,
                       size_t* val_start, size_t* val_len) {
    if (*pos + 2 > len) return false;
    if (data[*pos] != expected_tag) return false;
    size_t p = *pos + 1;
    uint8_t l0 = data[p++];
    size_t vlen = 0;
    if ((l0 & 0x80u) == 0) {
        vlen = l0;
    } else {
        size_t nbytes = l0 & 0x7fu;
        if (nbytes == 0 || nbytes > 4 || p + nbytes > len) return false;
        for (size_t i = 0; i < nbytes; ++i) {
            vlen = (vlen << 8) | data[p++];
        }
    }
    if (p + vlen > len) return false;
    *val_start = p;
    *val_len = vlen;
    *pos = p + vlen;
    return true;
}

// Unwrap PKCS#8 PrivateKeyInfo (SEQUENCE { INTEGER 0, SEQUENCE algId, OCTET STRING key })
// into inner SEC1 ECPrivateKey / PKCS#1 RSAPrivateKey DER, which is the exact format
// returned by AOSP's libsoft_attestation_cert.so.
inline bool unwrapPkcs8IfNeeded(uint8_t* buf, size_t* len, bool is_pkcs8_pem) {
    if (!is_pkcs8_pem) return *len > 2 && buf[0] == 0x30;
    size_t pos = 0, seq_start = 0, seq_len = 0;
    if (!derReadTlv(buf, *len, &pos, 0x30, &seq_start, &seq_len)) return false;
    size_t inner = seq_start;
    size_t seq_end = seq_start + seq_len;
    size_t ver_s = 0, ver_l = 0, alg_s = 0, alg_l = 0, oct_s = 0, oct_l = 0;
    if (!derReadTlv(buf, seq_end, &inner, 0x02, &ver_s, &ver_l)) return false;
    if (!derReadTlv(buf, seq_end, &inner, 0x30, &alg_s, &alg_l)) return false;
    if (!derReadTlv(buf, seq_end, &inner, 0x04, &oct_s, &oct_l)) return false;
    if (oct_l < 4 || buf[oct_s] != 0x30) return false;
    memmove(buf, buf + oct_s, oct_l);
    *len = oct_l;
    return true;
}

// Decode a single PEM block within [begin, end). Returns pointer after END line or nullptr.
inline const char* decodePemBlock(const char* begin, const char* end, uint8_t* dst,
                                  size_t dst_cap, size_t* out_len, bool* out_pkcs8) {
    const char* hdr = findInRange(begin, end, "-----BEGIN ");
    if (!hdr) return nullptr;
    const char* hdr_end = findInRange(hdr + 11, end, "-----");
    if (!hdr_end) return nullptr;
    if (out_pkcs8) {
        size_t label_len = static_cast<size_t>(hdr_end - (hdr + 11));
        *out_pkcs8 = (label_len == 11 && memcmp(hdr + 11, "PRIVATE KEY", 11) == 0);
    }
    const char* body = hdr_end + 5;
    const char* ftr = findInRange(body, end, "-----END ");
    if (!ftr) return nullptr;
    const char* ftr_end = findInRange(ftr + 9, end, "-----");
    if (!ftr_end) return nullptr;
    if (!base64Decode(body, static_cast<size_t>(ftr - body), dst, dst_cap, out_len)) {
        return nullptr;
    }
    return ftr_end + 5;
}

inline const char* findXmlOpenTag(const char* begin, const char* end, const char* tag) {
    const size_t tlen = strlen(tag);
    const char* cur = begin;
    while (cur < end) {
        const char* p = findInRange(cur, end, tag);
        if (!p || p + tlen >= end) return nullptr;
        const char after = p[tlen];
        if (after == '>' || after == ' ' || after == '\t' || after == '\r' || after == '\n') {
            return p;
        }
        cur = p + tlen;
    }
    return nullptr;
}

inline void parseKeyBlock(const char* begin, const char* end, KeyboxSlot* slot) {
    memset(slot, 0, sizeof(*slot));
    const char* pk_open = findXmlOpenTag(begin, end, "<PrivateKey");
    if (!pk_open) return;
    const char* pk_gt = findInRange(pk_open, end, ">");
    const char* pk_close = findInRange(pk_open, end, "</PrivateKey>");
    if (!pk_gt || !pk_close || pk_gt >= pk_close) return;

    bool is_pkcs8 = false;
    size_t key_len = 0;
    if (!decodePemBlock(pk_gt + 1, pk_close, slot->key_der, kMaxKeyDer, &key_len, &is_pkcs8)) {
        return;
    }
    if (!unwrapPkcs8IfNeeded(slot->key_der, &key_len, is_pkcs8)) return;
    slot->key_len = key_len;

    const char* cur = begin;
    while (cur < end && slot->cert_count < kMaxCertChain) {
        const char* c_open = findXmlOpenTag(cur, end, "<Certificate");
        if (!c_open) break;
        const char* c_gt = findInRange(c_open, end, ">");
        const char* c_close = findInRange(c_open, end, "</Certificate>");
        if (!c_gt || !c_close || c_gt >= c_close) break;
        size_t clen = 0;
        if (decodePemBlock(c_gt + 1, c_close, slot->cert_der[slot->cert_count], kMaxCertDer,
                           &clen, nullptr) &&
            clen > 2 && slot->cert_der[slot->cert_count][0] == 0x30) {
            slot->cert_len[slot->cert_count] = clen;
            slot->cert_count++;
        }
        cur = c_close + 14;
    }
    slot->valid = (slot->key_len > 0 && slot->cert_count > 0);
}

inline void parseKeyboxXml(const char* xml, size_t xml_len, Config* cfg) {
    const char* cur = xml;
    const char* end = xml + xml_len;
    while (cur < end) {
        const char* k_open = findXmlOpenTag(cur, end, "<Key");
        if (!k_open) break;
        const char* k_gt = findInRange(k_open, end, ">");
        const char* k_close = findInRange(k_open, end, "</Key>");
        if (!k_gt || !k_close || k_gt >= k_close) break;
        if (findInRange(k_open, k_gt, "algorithm=\"ecdsa\"") ||
            findInRange(k_open, k_gt, "algorithm=\"ec\"") ||
            findInRange(k_open, k_gt, "algorithm='ecdsa'") ||
            findInRange(k_open, k_gt, "algorithm='ec'")) {
            if (!cfg->ec.valid) parseKeyBlock(k_gt + 1, k_close, &cfg->ec);
        } else if (findInRange(k_open, k_gt, "algorithm=\"rsa\"") ||
                   findInRange(k_open, k_gt, "algorithm='rsa'")) {
            if (!cfg->rsa.valid) parseKeyBlock(k_gt + 1, k_close, &cfg->rsa);
        }
        cur = k_close + 6;
    }
}

// Parse pocket-teesim.json into cfg using caller-provided scratch buffer for XML decoding.
inline void parseConfigJson(const char* text, size_t len, Config* cfg, uint8_t* xml_scratch,
                            size_t xml_scratch_cap) {
    initDefaults(cfg);
    if (!text || len == 0) return;
    const char* end = text + len;

    // 1. Parse bootInfo section.
    const char* bi = findInRange(text, end, "\"bootInfo\"");
    if (bi) {
        const char* open = findInRange(bi, end, "{");
        const char* close = open ? findInRange(open, end, "}") : nullptr;
        if (open && close && close > open) {
            long state = 0;
            if (readJsonInteger(open, close, "\"verifiedBootState\"", &state) &&
                state >= 0 && state <= 3) {
                cfg->boot_state = static_cast<int32_t>(state);
            }
            bool locked = true;
            if (readJsonBoolean(open, close, "\"deviceLocked\"", &locked)) {
                cfg->device_locked = locked;
            }
            const char *vb = nullptr, *ve = nullptr;
            if (readJsonString(open, close, "\"verifiedBootKey\"", &vb, &ve)) {
                decodeHex32(vb, ve, cfg->boot_key);
            }
            if (readJsonString(open, close, "\"verifiedBootHash\"", &vb, &ve)) {
                decodeHex32(vb, ve, cfg->boot_hash);
            }
        }
    }

    // 2. Parse optional owner-supplied keyboxB64 from profiles (first valid keybox wins).
    if (!xml_scratch || xml_scratch_cap == 0) return;
    const char* search = text;
    while (search < end && (!cfg->ec.valid || !cfg->rsa.valid)) {
        const char* kb_begin = nullptr;
        const char* kb_end = nullptr;
        if (!readJsonString(search, end, "\"keyboxB64\"", &kb_begin, &kb_end)) break;
        search = kb_end + 1;
        size_t kb_len = static_cast<size_t>(kb_end - kb_begin);
        if (kb_len < 16 || kb_begin[0] == '<') continue;  // skip template placeholder
        size_t xml_len = 0;
        if (base64Decode(kb_begin, kb_len, xml_scratch, xml_scratch_cap, &xml_len)) {
            parseKeyboxXml(reinterpret_cast<const char*>(xml_scratch), xml_len, cfg);
        }
    }
}

}  // namespace pocket_teesim
