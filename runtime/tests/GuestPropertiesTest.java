// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;

/** Host unit tests for {@link GuestProperties}. */
public final class GuestPropertiesTest {
    public static void main(String[] args) throws Exception {
        testParseValidAndInvalid();
        testApplyOverrideUpdateAndRestore();
        testTeesimJsonMergeAndKeyboxValidation();
        System.out.println("PASS: GuestPropertiesTest (3/3)");
    }

    private static void testParseValidAndInvalid() {
        Map<String, String> parsed = GuestProperties.parse(
            "# comment\n\n  ro.debuggable=0\nro.product.model=My Phone=2\nro.boot.verifiedbootstate=yellow\r\n");
        expect(parsed.size() == 3, "expected 3 parsed properties");
        expect("0".equals(parsed.get("ro.debuggable")), "ro.debuggable=0");
        expect("My Phone=2".equals(parsed.get("ro.product.model")), "value containing '='");
        expect("yellow".equals(parsed.get("ro.boot.verifiedbootstate")), "verifiedbootstate=yellow");

        expectThrows(() -> GuestProperties.parse("missing_equals"), "missing '=' must throw");
        expectThrows(() -> GuestProperties.parse("bad key=1"), "spaces in key must throw");
        expectThrows(() -> GuestProperties.parse("bad..key=1"), "double dot in key must throw");
        expectThrows(() -> GuestProperties.parse(".leading=1"), "leading dot must throw");
        expectThrows(() -> GuestProperties.parse("ro.test=has\u0000nul"), "NUL byte must throw");
    }

    private static void testApplyOverrideUpdateAndRestore() throws Exception {
        File tmpDir = Files.createTempDirectory("guest-props-test").toFile();
        File state = new File(tmpDir, ".pocket-custom-props");
        String base = "ro.product.model=Pocket\nro.hw_timeout_multiplier=4\nro.boot.verifiedbootstate=green\n";

        // 1. Add a new prop, override an existing prop, and override a managed boot prop.
        Map<String, String> overrides = new LinkedHashMap<>();
        overrides.put("ro.debuggable", "0");
        overrides.put("ro.hw_timeout_multiplier", "2");
        overrides.put("ro.boot.verifiedbootstate", "yellow");
        String step1 = GuestProperties.apply(overrides, state, base);
        expect(step1.contains("ro.debuggable=0\n"), "added ro.debuggable=0");
        expect(step1.contains("ro.hw_timeout_multiplier=2\n"), "overrode multiplier to 2");
        expect(step1.contains("ro.boot.verifiedbootstate=yellow\n"), "overrode boot state to yellow");
        expect(state.isFile(), "state file persisted");

        // 2. Remove ro.debuggable & ro.hw_timeout_multiplier & ro.boot.verifiedbootstate.
        // Simulate AttestationPreload32 freshly projecting ro.boot.verifiedbootstate=green first.
        String afterBootProj = step1.replace("ro.boot.verifiedbootstate=yellow", "ro.boot.verifiedbootstate=green");
        String step2 = GuestProperties.apply(Collections.emptyMap(), state, afterBootProj);
        expect(!step2.contains("ro.debuggable="), "removed added ro.debuggable");
        expect(step2.contains("ro.hw_timeout_multiplier=4\n"), "restored original multiplier=4");
        expect(step2.contains("ro.boot.verifiedbootstate=green\n"), "kept freshly projected boot state");
        expect(!state.exists(), "state file cleaned up when overrides empty");
    }

    private static void testTeesimJsonMergeAndKeyboxValidation() throws Exception {
        String template = "{\n"
            + "  \"type\": \"config\",\n"
            + "  \"epoch\": 1,\n"
            + "  \"bootInfo\": {\n"
            + "    \"deviceLocked\": true,\n"
            + "    \"verifiedBootState\": 0,\n"
            + "    \"strongBoxAvailable\": false\n"
            + "  },\n"
            + "  \"profiles\": [{\"id\": \"pocket-owner\", \"keyboxB64\": \"<placeholder>\"}]\n"
            + "}\n";

        String xml = "<AndroidAttestation><Keybox><Key algorithm=\"ecdsa\">"
            + "<PrivateKey format=\"pem\">-----BEGIN EC PRIVATE KEY-----\nAAAA\n-----END EC PRIVATE KEY-----</PrivateKey>"
            + "<Certificate format=\"pem\">-----BEGIN CERTIFICATE-----\nBBBB\n-----END CERTIFICATE-----</Certificate>"
            + "</Key></Keybox></AndroidAttestation>";
        String kbB64 = GuestProperties.validateAndEncodeKeyboxXml(xml.getBytes(StandardCharsets.UTF_8));
        expect(kbB64.length() > 32, "keybox encoded");

        String hex64 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        GuestProperties.TeesimSettings s = new GuestProperties.TeesimSettings(1, false, hex64, "", kbB64);
        String merged = GuestProperties.mergeTeesimJson(template, s);
        GuestProperties.TeesimSettings roundtrip = GuestProperties.parseTeesimJson(merged);
        expect(roundtrip.verifiedBootState == 1, "state roundtrip");
        expect(!roundtrip.deviceLocked, "locked roundtrip");
        expect(hex64.equals(roundtrip.verifiedBootKeyHex), "boot key hex roundtrip");
        expect("".equals(roundtrip.verifiedBootHashHex), "empty boot hash omitted");
        expect(kbB64.equals(roundtrip.keyboxB64), "keybox roundtrip");
        expect(roundtrip.summary().contains("Self-signed (yellow)") && roundtrip.summary().contains("Custom keybox"),
            "summary format");

        expectThrows(() -> GuestProperties.validateHexOrEmpty("key", "abcd"), "short hex must fail");
        expectThrows(() -> GuestProperties.validateAndEncodeKeyboxXml("not xml".getBytes(StandardCharsets.UTF_8)),
            "invalid keybox must fail");
    }

    private static void expect(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void expectThrows(Runnable r, String msg) {
        try {
            r.run();
        } catch (IllegalArgumentException expected) {
            return;
        }
        throw new AssertionError(msg);
    }
}
