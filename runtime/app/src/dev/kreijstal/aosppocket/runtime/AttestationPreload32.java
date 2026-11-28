// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.content.Context;
import android.system.Os;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Android 12L (API 32) TEESimulator activation.
 *
 * <p>The API 32 guest is a container whose platform files are plain files under
 * the Manager's image root, so the API 9 equivalent of {@code guest_paths.c}'s
 * keystore preload is an {@code LD_PRELOAD} entry for the guest's own init: the
 * guest starts {@code pocket-keystore} (keystore2) and {@code pocket-keymaster}
 * (the stock software Keymaster HAL) from {@code system/etc/init/pocket-runtime.rc}.
 * The attestation identity is produced by the Keymaster HAL, so the preload goes
 * on {@code pocket-keymaster}.
 *
 * <p>Activation is data, not code: an owner-only marker file
 * ({@code system-data/misc/keystore/pocket-attestation-backend}) selects the
 * backend, and an owner-supplied {@code pocket-teesim.json} must exist beside
 * it. Both are projected by {@link AttestationBackend} on the feature branch;
 * this class deliberately duplicates the two paths so it also applies to a tree
 * that does not yet carry that class.
 */
final class AttestationPreload32 {
    /** Same value as {@code AttestationBackend.TEESIMULATOR}. */
    private static final String TEESIMULATOR = "teesimulator";
    /** Same value as {@code AttestationBackend.HOST_PASSTHROUGH}. */
    private static final String HOST_PASSTHROUGH = "host-passthrough";
    /** Verified-boot properties managed per attestation backend. */
    private static final String[] BOOT_PROPS = {
        "ro.boot.verifiedbootstate",
        "ro.boot.flash.locked",
        "ro.boot.vbmeta.device_state",
        "ro.boot.veritymode",
    };
    private static final Set<String> BOOT_PROP_SET = new LinkedHashSet<>(Arrays.asList(BOOT_PROPS));
    /** Same paths as {@code AttestationBackend.MARKER}/{@code TEESIM_CONFIG}. */
    private static final String MARKER = "system-data/misc/keystore/pocket-attestation-backend";
    private static final String CONFIG = "system-data/misc/keystore/pocket-teesim.json";
    private static final String LIBRARY = "system/lib64/libpocket_teesim_api32.so";
    private static final String RC = "system/etc/init/pocket-runtime.rc";
    private static final String RC_BACKUP = "system/etc/init/pocket-runtime.rc.pocket-original";
    private static final String SERVICE = "service pocket-keymaster /system/bin/pocket-crypto-api32";

    private AttestationPreload32() {}

    /** Project (or retire) the preload. Safe to call on every boot. */
    static void apply(Context context, File root) throws IOException {
        File rc = child(root, RC);
        if (!rc.isFile()) return;
        boolean selected = backend(root).equals(TEESIMULATOR);
        File config = child(root, CONFIG);
        File library = child(root, LIBRARY);
        if (selected) {
            // The image is downloaded, so the library and the owner configuration
            // travel in the APK. The library belongs to the Manager and is
            // replaced whenever the APK carries a different build; the owner's
            // pocket-teesim.json is only installed when missing.
            installAsset(context, "teesim/libpocket_teesim_api32.so", library, 0755, true);
            installAsset(context, "teesim/pocket-teesim.json", config, 0644, false);
            GuestProperties.projectTeesimConfig(context, root);
        }
        boolean wanted = selected && config.isFile() && library.isFile();
        String text = new String(Files.readAllBytes(rc.toPath()), StandardCharsets.UTF_8);
        String entry = ":" + library.getPath().substring(root.getPath().length());
        if (wanted) {
            if (text.contains(entry)) return;
            String patched = insert(text, entry);
            if (patched == null) throw new IOException("pocket-keymaster has no LD_PRELOAD line to extend");
            File backup = child(root, RC_BACKUP);
            if (!backup.isFile())
                Files.copy(rc.toPath(), backup.toPath(), StandardCopyOption.COPY_ATTRIBUTES);
            write(rc, patched);
        } else {
            File backup = child(root, RC_BACKUP);
            if (!backup.isFile()) return;      // nothing was projected
            Files.copy(backup.toPath(), rc.toPath(), StandardCopyOption.REPLACE_EXISTING);
            Files.delete(backup.toPath());
        }
    }

    /**
     * Install an APK asset into the image. With {@code refresh} an existing file
     * is replaced when its bytes differ; without it an existing file wins.
     */
    private static void installAsset(Context context, String asset, File target, int mode,
            boolean refresh) throws IOException {
        if (target.isFile() && !refresh) return;
        File parent = target.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs())
            throw new IOException("Cannot create " + parent);
        Path staged = new File(target.getPath() + ".new").toPath();
        try (InputStream in = context.getAssets().open(asset)) {
            Files.copy(in, staged, StandardCopyOption.REPLACE_EXISTING);
        }
        if (target.isFile() && java.util.Arrays.equals(Files.readAllBytes(staged), Files.readAllBytes(target.toPath()))) {
            Files.delete(staged);
            return;
        }
        chmod(staged.toString(), mode);
        Files.move(staged, target.toPath(), StandardCopyOption.REPLACE_EXISTING);
    }

    /** Backend recorded in the prepared image; a missing marker means built-in Keymaster. */
    static String backend(File root) {
        try {
            return new String(Files.readAllBytes(child(root, MARKER).toPath()), StandardCharsets.UTF_8).trim();
        } catch (IOException | RuntimeException missing) {
            return "local-software";
        }
    }

    /**
     * Project {@code ro.boot.*} verified-boot properties into {@code pocket-profile.prop}
     * to match the guest's active attestation backend (and strip stale ones when disabled).
     */
    static String projectBootProperties(File root, String profileContent) throws IOException {
        String selected = backend(root);
        String teesimJson = null;
        Map<String, String> hostProps = null;
        if (TEESIMULATOR.equals(selected)) {
            File config = child(root, CONFIG);
            if (config.isFile()) {
                teesimJson = new String(Files.readAllBytes(config.toPath()), StandardCharsets.UTF_8);
            }
        } else if (HOST_PASSTHROUGH.equals(selected)) {
            hostProps = readHostBootProperties();
        }
        return projectBootProperties(selected, teesimJson, hostProps, profileContent);
    }

    static String projectBootProperties(String selected, String teesimJson,
            Map<String, String> hostProps, String profileContent) {
        StringBuilder out = new StringBuilder();
        for (String line : profileContent.split("\n", -1)) {
            int eq = line.indexOf('=');
            if (eq > 0 && BOOT_PROP_SET.contains(line.substring(0, eq).trim())) continue;
            if (out.length() > 0) out.append('\n');
            out.append(line);
        }
        String base = out.toString();
        Map<String, String> props = new LinkedHashMap<>();
        if (TEESIMULATOR.equals(selected) && teesimJson != null) {
            String bootBlock = bootInfoSection(teesimJson);
            int state = readInt(bootBlock, "verifiedBootState", 0);
            boolean locked = readBoolean(bootBlock, "deviceLocked", true);
            String color = bootStateColor(state);
            props.put("ro.boot.verifiedbootstate", color);
            props.put("ro.boot.flash.locked", locked ? "1" : "0");
            props.put("ro.boot.vbmeta.device_state", locked ? "locked" : "unlocked");
            if (state == 0 && locked) {
                props.put("ro.boot.veritymode", "enforcing");
            }
        } else if (HOST_PASSTHROUGH.equals(selected) && hostProps != null) {
            for (String key : BOOT_PROPS) {
                String value = hostProps.get(key);
                if (value != null && !value.isEmpty() && value.indexOf('\n') < 0 && value.indexOf('\r') < 0) {
                    props.put(key, value);
                }
            }
        }
        if (props.isEmpty()) return base.endsWith("\n") || base.isEmpty() ? base : base + "\n";
        StringBuilder result = new StringBuilder(base);
        if (result.length() > 0 && result.charAt(result.length() - 1) != '\n') result.append('\n');
        for (Map.Entry<String, String> entry : props.entrySet()) {
            result.append(entry.getKey()).append('=').append(entry.getValue()).append('\n');
        }
        return result.toString();
    }

    private static String bootInfoSection(String json) {
        int key = json.indexOf("\"bootInfo\"");
        if (key < 0) return "";
        int open = json.indexOf('{', key);
        if (open < 0) return "";
        int close = json.indexOf('}', open);
        return close > open ? json.substring(open, close + 1) : "";
    }

    private static int readInt(String text, String key, int fallback) {
        Matcher m = Pattern.compile("\"" + Pattern.quote(key) + "\"\\s*:\\s*(-?\\d+)").matcher(text);
        if (!m.find()) return fallback;
        try {
            return Integer.parseInt(m.group(1));
        } catch (NumberFormatException ignored) {
            return fallback;
        }
    }

    private static boolean readBoolean(String text, String key, boolean fallback) {
        Matcher m = Pattern.compile("\"" + Pattern.quote(key) + "\"\\s*:\\s*(true|false)").matcher(text);
        return m.find() ? "true".equals(m.group(1)) : fallback;
    }

    private static String bootStateColor(int state) {
        switch (state) {
            case 0: return "green";
            case 1: return "yellow";
            case 2: return "orange";
            case 3: return "red";
            default: return "orange";
        }
    }

    private static Map<String, String> readHostBootProperties() {
        Map<String, String> values = new LinkedHashMap<>();
        try {
            Class<?> sp = Class.forName("android.os.SystemProperties");
            java.lang.reflect.Method get = sp.getMethod("get", String.class, String.class);
            for (String key : BOOT_PROPS) {
                String value = (String) get.invoke(null, key, "");
                if (value != null && !value.isEmpty()) values.put(key, value);
            }
        } catch (Exception ignored) {
            // Host SystemProperties unavailable; leave unset.
        }
        return values;
    }

    /**
     * Append {@code entry} to the {@code setenv LD_PRELOAD} line of the
     * {@code pocket-keymaster} service block. Returns null when the block has no
     * such line (the guest image always does).
     */
    private static String insert(String text, String entry) {
        String[] lines = text.split("\n", -1);
        boolean block = false;
        for (int i = 0; i < lines.length; i++) {
            String line = lines[i];
            if (line.startsWith("service ")) block = line.trim().equals(SERVICE);
            if (!block) continue;
            String trimmed = line.trim();
            if (!trimmed.startsWith("setenv LD_PRELOAD ")) continue;
            lines[i] = line + entry;
            return String.join("\n", lines);
        }
        return null;
    }

    private static void chmod(String path, int mode) throws IOException {
        try {
            Os.chmod(path, mode);
        } catch (android.system.ErrnoException error) {
            throw new IOException("Cannot chmod " + path, error);
        }
    }

    private static void write(File file, String text) throws IOException {
        Path staged = new File(file.getPath() + ".new").toPath();
        Files.write(staged, text.getBytes(StandardCharsets.UTF_8));
        chmod(staged.toString(), 0644);
        Files.move(staged, file.toPath(), StandardCopyOption.REPLACE_EXISTING);
    }

    private static File child(File root, String relative) throws IOException {
        File file = new File(root, relative);
        String canonical = file.getCanonicalPath();
        if (!canonical.startsWith(root.getCanonicalPath() + "/"))
            throw new IOException("Attestation projection escapes the guest image");
        return file;
    }
}
