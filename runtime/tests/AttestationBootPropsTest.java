// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import java.util.*;

/** Verifies per-backend verified-boot property projection into pocket-profile.prop. */
public final class AttestationBootPropsTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static Map<String, String> parse(String text) {
        Map<String, String> out = new LinkedHashMap<>();
        for (String line : text.split("\n")) {
            int eq = line.indexOf('=');
            if (eq > 0) out.put(line.substring(0, eq).trim(), line.substring(eq + 1).trim());
        }
        return out;
    }

    public static void main(String[] args) {
        String base = "ro.product.model=AOSP Pocket\nro.crypto.state=encrypted\n";

        // 1. TEESimulator with verifiedBootState=0, deviceLocked=true -> green, locked=1, enforcing.
        String tsGreen = "{\"bootInfo\":{\"verifiedBootState\":0,\"deviceLocked\":true}}";
        String outGreen = AttestationPreload32.projectBootProperties("teesimulator", tsGreen, null, base);
        Map<String, String> m = parse(outGreen);
        check("green".equals(m.get("ro.boot.verifiedbootstate")), "expected green: " + m);
        check("1".equals(m.get("ro.boot.flash.locked")), "expected locked=1: " + m);
        check("locked".equals(m.get("ro.boot.vbmeta.device_state")), "expected vbmeta locked: " + m);
        check("enforcing".equals(m.get("ro.boot.veritymode")), "expected enforcing: " + m);
        check("AOSP Pocket".equals(m.get("ro.product.model")), "preserved unrelated prop");

        // 2. TEESimulator with verifiedBootState=2, deviceLocked=false -> orange, locked=0, no enforcing.
        String tsOrange = "{\"bootInfo\":{\"verifiedBootState\":2,\"deviceLocked\":false}}";
        Map<String, String> m2 = parse(AttestationPreload32.projectBootProperties("teesimulator", tsOrange, null, outGreen));
        check("orange".equals(m2.get("ro.boot.verifiedbootstate")), "expected orange: " + m2);
        check("0".equals(m2.get("ro.boot.flash.locked")), "expected locked=0: " + m2);
        check("unlocked".equals(m2.get("ro.boot.vbmeta.device_state")), "expected vbmeta unlocked: " + m2);
        check(!m2.containsKey("ro.boot.veritymode"), "veritymode should be omitted when orange/unlocked: " + m2);

        // 3. TEESimulator with verifiedBootState=1 -> yellow, 3 -> red.
        check("yellow".equals(parse(AttestationPreload32.projectBootProperties(
            "teesimulator", "{\"bootInfo\":{\"verifiedBootState\":1,\"deviceLocked\":true}}", null, base))
            .get("ro.boot.verifiedbootstate")), "expected yellow");
        check("red".equals(parse(AttestationPreload32.projectBootProperties(
            "teesimulator", "{\"bootInfo\":{\"verifiedBootState\":3,\"deviceLocked\":false}}", null, base))
            .get("ro.boot.verifiedbootstate")), "expected red");

        // 4. Switching back to local-software strips all previously projected boot properties.
        Map<String, String> mLocal = parse(AttestationPreload32.projectBootProperties("local-software", null, null, outGreen));
        check(!mLocal.containsKey("ro.boot.verifiedbootstate"), "stale verifiedbootstate remained");
        check(!mLocal.containsKey("ro.boot.flash.locked"), "stale flash.locked remained");
        check(!mLocal.containsKey("ro.boot.vbmeta.device_state"), "stale vbmeta remained");
        check(!mLocal.containsKey("ro.boot.veritymode"), "stale veritymode remained");
        check("encrypted".equals(mLocal.get("ro.crypto.state")), "preserved ro.crypto.state");

        // 5. Host-passthrough mirrors supplied host boot properties only.
        Map<String, String> host = new LinkedHashMap<>();
        host.put("ro.boot.verifiedbootstate", "orange");
        host.put("ro.boot.flash.locked", "0");
        Map<String, String> mHost = parse(AttestationPreload32.projectBootProperties("host-passthrough", null, host, outGreen));
        check("orange".equals(mHost.get("ro.boot.verifiedbootstate")), "expected host orange: " + mHost);
        check("0".equals(mHost.get("ro.boot.flash.locked")), "expected host locked=0: " + mHost);
        check(!mHost.containsKey("ro.boot.veritymode"), "did not fabricate host veritymode");

        // 6. TEESimulator without config strips stale boot properties rather than fabricating.
        Map<String, String> mMissing = parse(AttestationPreload32.projectBootProperties("teesimulator", null, null, outGreen));
        check(!mMissing.containsKey("ro.boot.verifiedbootstate"), "missing config must not project boot props");

        System.out.println("PASS: AttestationBootPropsTest (teesimulator 0/1/2/3, local-software strip, host-passthrough mirror)");
    }
}
