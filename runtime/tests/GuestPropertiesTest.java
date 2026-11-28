// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Collections;
import java.util.Map;

public final class GuestPropertiesTest {
    public static void main(String[] args) throws Exception {
        testParse();
        testRestoreAfterWriteFailure();
        System.out.println("PASS: GuestPropertiesTest (2/2)");
    }

    private static void testParse() {
        Map<String, String> properties = GuestProperties.parse(
            "# comment\n\ndebug.hwui.profile=false\npersist.example.test=one=two\r\n");
        expect(properties.size() == 2, "expected two startup defaults");
        expect("false".equals(properties.get("debug.hwui.profile")), "debug default");
        expect("one=two".equals(properties.get("persist.example.test")), "value contains '='");
        expectInvalid("missing_equals");
        expectInvalid("debug.bad..key=1");
        expectInvalid("debug.test=has\u0000nul");
        expectInvalid("ro.product.model=Example");
    }

    private static void testRestoreAfterWriteFailure() throws Exception {
        File dir = Files.createTempDirectory("guest-properties-test").toFile();
        File profile = new File(dir, "profile.prop");
        File next = new File(dir, "profile.next");
        File state = new File(dir, "state.json");
        String original = "debug.hwui.profile=false\nro.product.model=Pocket\n";
        try {
            GuestProperties.write(GuestProperties.parse(
                "debug.hwui.profile=true\npersist.example.test=1"), state, profile, next, original);
            String modified = read(profile);
            expect(modified.contains("debug.hwui.profile=true\n"), "existing value overridden");
            expect(modified.contains("persist.example.test=1\n"), "new value added");
            try {
                GuestProperties.write(Collections.emptyMap(), state, profile,
                    new File(dir, "missing/next"), modified);
                throw new AssertionError("expected failed profile write");
            } catch (IOException expected) {
                expect(state.isFile(), "originals retained for retry");
                expect(modified.equals(read(profile)), "profile retained for retry");
            }
            GuestProperties.write(Collections.emptyMap(), state, profile, next, modified);
            expect(original.equals(read(profile)), "original profile restored");
            expect(!state.exists(), "cleared state");
        } finally {
            Files.deleteIfExists(profile.toPath());
            Files.deleteIfExists(next.toPath());
            Files.deleteIfExists(state.toPath());
            Files.deleteIfExists(new File(dir, "state.json.new").toPath());
            Files.deleteIfExists(dir.toPath());
        }
    }

    private static String read(File file) throws IOException {
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
    }

    private static void expect(boolean condition, String message) {
        if (!condition) throw new AssertionError(message);
    }

    private static void expectInvalid(String text) {
        try {
            GuestProperties.parse(text);
            throw new AssertionError("expected invalid input");
        } catch (IllegalArgumentException expected) {
            // Rejected.
        }
    }
}
