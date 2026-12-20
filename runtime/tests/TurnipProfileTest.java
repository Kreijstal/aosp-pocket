// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import java.io.File;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;

/** Exercise Manager's child exit handling and reversible API 32 driver choice on Linux. */
public final class TurnipProfileTest {
    public static void main(String[] args) throws Exception {
        String software = new String(Files.readAllBytes(Paths.get("runtime/api32/software-graphics.prop")), "UTF-8");
        String expected = software.replace("ro.hardware.egl=swiftshader", "ro.hardware.egl=mesa")
                                  .replace("ro.hardware.gralloc=pocket", "ro.hardware.gralloc=turnip");
        if (software.equals(expected)) throw new AssertionError("Missing software profile");
        int pid = Integer.parseInt(new File("/proc/self").getCanonicalFile().getName());
        Path root = Files.createTempDirectory("pocket-turnip-");
        Path bin = Files.createDirectories(root.resolve("system/bin"));
        Path log = Files.createDirectory(root.resolve("logs")).resolve("turnip-check.log");
        Path check = bin.resolve("pocket-turnip-check");
        try {
            Files.copy(Paths.get("/bin/true"), check);
            String profile = DirectImage.graphicsProfile(software, DirectImage.checkTurnip(root.toFile(), pid));
            if (!expected.equals(profile)) throw new AssertionError("Drivers did not switch together");
            if (!profile.equals(DirectImage.graphicsProfile(profile, true)))
                throw new AssertionError("Repeated boot changed the profile");
            Files.copy(Paths.get("/bin/false"), check, StandardCopyOption.REPLACE_EXISTING);
            String fallback = DirectImage.graphicsProfile(profile, DirectImage.checkTurnip(root.toFile(), pid));
            if (!software.equals(fallback)) throw new AssertionError("Failed check did not restore software rendering");
            if (!software.equals(DirectImage.graphicsProfile(profile, false)))
                throw new AssertionError("Turning acceleration off did not restore the original profile");
        } finally {
            Files.deleteIfExists(check);
            Files.deleteIfExists(log);
            Files.delete(log.getParent());
            Files.delete(bin);
            Files.delete(bin.getParent());
            Files.delete(root);
        }
        System.out.println("API32_TURNIP_PROFILE_PASS");
    }
}
