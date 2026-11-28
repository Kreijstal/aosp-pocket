// SPDX-License-Identifier: GPL-3.0-only
// Host unit tests for runtime/attestation/api32/teesim_config.h.

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <string>

#include "teesim_config.h"

namespace {

std::string b64Encode(const uint8_t* data, size_t len) {
    static const char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3f]);
        out.push_back(kTable[(v >> 12) & 0x3f]);
        out.push_back(i + 1 < len ? kTable[(v >> 6) & 0x3f] : '=');
        out.push_back(i + 2 < len ? kTable[v & 0x3f] : '=');
    }
    return out;
}

void testTemplateDefaults() {
    const char* json = R"({
      "type": "config",
      "bootInfo": {
        "deviceLocked": true,
        "verifiedBootState": 0
      },
      "profiles": [{
        "id": "pocket-owner",
        "keyboxB64": "<base64 of the owner-supplied keybox.xml>"
      }]
    })";
    pocket_teesim::Config cfg;
    uint8_t scratch[pocket_teesim::kMaxXmlBytes];
    pocket_teesim::parseConfigJson(json, strlen(json), &cfg, scratch, sizeof(scratch));
    assert(cfg.boot_state == 0);
    assert(cfg.device_locked == true);
    assert(cfg.boot_key[0] == 0x50);
    assert(cfg.boot_hash[0] == 0x50);
    assert(!cfg.ec.valid);
    assert(!cfg.rsa.valid);
}

void testCustomBootInfoAndHex() {
    const char* json = R"({
      "bootInfo": {
        "deviceLocked": false,
        "verifiedBootState": 2,
        "verifiedBootKey": "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff",
        "verifiedBootHash": "ffeeddccbbaa99887766554433221100ffeeddccbbaa99887766554433221100"
      }
    })";
    pocket_teesim::Config cfg;
    uint8_t scratch[pocket_teesim::kMaxXmlBytes];
    pocket_teesim::parseConfigJson(json, strlen(json), &cfg, scratch, sizeof(scratch));
    assert(cfg.boot_state == 2);
    assert(cfg.device_locked == false);
    assert(cfg.boot_key[0] == 0x00 && cfg.boot_key[1] == 0x11 && cfg.boot_key[31] == 0xff);
    assert(cfg.boot_hash[0] == 0xff && cfg.boot_hash[1] == 0xee && cfg.boot_hash[31] == 0x00);
}

void testKeyboxXmlPkcs8AndSec1() {
    // Minimal synthetic ASN.1 DER structures:
    // Inner EC key: SEQUENCE { 01 02 03 04 }
    const uint8_t inner_ec[] = {0x30, 0x04, 0x01, 0x02, 0x03, 0x04};
    // PKCS#8 wrapper around inner_ec:
    // SEQUENCE { INTEGER 0, SEQUENCE { NULL }, OCTET STRING inner_ec }
    const uint8_t pkcs8_ec[] = {
        0x30, 0x0f,
        0x02, 0x01, 0x00,
        0x30, 0x02, 0x05, 0x00,
        0x04, 0x06, 0x30, 0x04, 0x01, 0x02, 0x03, 0x04,
    };
    const uint8_t cert1[] = {0x30, 0x05, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    const uint8_t cert2[] = {0x30, 0x03, 0x11, 0x22, 0x33};
    const uint8_t rsa_key[] = {0x30, 0x06, 0x02, 0x01, 0x00, 0x02, 0x01, 0x07};

    std::string xml =
        "<AndroidAttestation><NumberOfKeyboxes>1</NumberOfKeyboxes><Keybox DeviceID=\"test\">"
        "<Key algorithm=\"ecdsa\">"
        "<PrivateKey format=\"pem\">-----BEGIN PRIVATE KEY-----\n" +
        b64Encode(pkcs8_ec, sizeof(pkcs8_ec)) +
        "\n-----END PRIVATE KEY-----</PrivateKey>"
        "<CertificateChain><NumberOfCertificates>2</NumberOfCertificates>"
        "<Certificate format=\"pem\">-----BEGIN CERTIFICATE-----\n" +
        b64Encode(cert1, sizeof(cert1)) +
        "\n-----END CERTIFICATE-----</Certificate>"
        "<Certificate format=\"pem\">-----BEGIN CERTIFICATE-----\n" +
        b64Encode(cert2, sizeof(cert2)) +
        "\n-----END CERTIFICATE-----</Certificate>"
        "</CertificateChain></Key>"
        "<Key algorithm=\"rsa\">"
        "<PrivateKey format=\"pem\">-----BEGIN RSA PRIVATE KEY-----\n" +
        b64Encode(rsa_key, sizeof(rsa_key)) +
        "\n-----END RSA PRIVATE KEY-----</PrivateKey>"
        "<CertificateChain><NumberOfCertificates>1</NumberOfCertificates>"
        "<Certificate format=\"pem\">-----BEGIN CERTIFICATE-----\n" +
        b64Encode(cert1, sizeof(cert1)) +
        "\n-----END CERTIFICATE-----</Certificate>"
        "</CertificateChain></Key>"
        "</Keybox></AndroidAttestation>";

    std::string json = std::string("{\"bootInfo\":{\"deviceLocked\":true,\"verifiedBootState\":0},"
                                   "\"profiles\":[{\"keyboxB64\":\"") +
                       b64Encode(reinterpret_cast<const uint8_t*>(xml.data()), xml.size()) +
                       "\"}]}";

    pocket_teesim::Config cfg;
    uint8_t scratch[pocket_teesim::kMaxXmlBytes];
    pocket_teesim::parseConfigJson(json.c_str(), json.size(), &cfg, scratch, sizeof(scratch));

    assert(cfg.ec.valid);
    assert(cfg.ec.key_len == sizeof(inner_ec));
    assert(memcmp(cfg.ec.key_der, inner_ec, sizeof(inner_ec)) == 0);
    assert(cfg.ec.cert_count == 2);
    assert(cfg.ec.cert_len[0] == sizeof(cert1));
    assert(memcmp(cfg.ec.cert_der[0], cert1, sizeof(cert1)) == 0);
    assert(cfg.ec.cert_len[1] == sizeof(cert2));
    assert(memcmp(cfg.ec.cert_der[1], cert2, sizeof(cert2)) == 0);

    assert(cfg.rsa.valid);
    assert(cfg.rsa.key_len == sizeof(rsa_key));
    assert(memcmp(cfg.rsa.key_der, rsa_key, sizeof(rsa_key)) == 0);
    assert(cfg.rsa.cert_count == 1);
    assert(cfg.rsa.cert_len[0] == sizeof(cert1));
}

}  // namespace

int main() {
    testTemplateDefaults();
    testCustomBootInfoAndHex();
    testKeyboxXmlPkcs8AndSec1();
    printf("PASS: test_boot_context (3/3)\n");
    return 0;
}
