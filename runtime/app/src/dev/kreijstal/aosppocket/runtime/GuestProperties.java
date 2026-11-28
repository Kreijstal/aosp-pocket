// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.content.Context;
import android.content.SharedPreferences;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Owner-customizable guest system properties and TEESimulator attestation
 * configuration persisted in Pocket Manager and projected before guest init
 * starts (never via post-boot {@code resetprop} and never hardcoded in the
 * downloaded image).
 */
final class GuestProperties {
    private static final String PROPS_PREFS = "guest-properties";
    private static final String KEY_RAW_PROPS = "raw_overrides";
    private static final String STATE_FILE = "system/etc/.pocket-custom-props";

    private static final String TEESIM_PREFS = "guest-teesim-settings";
    private static final String KEY_CUSTOMIZED = "customized";
    private static final String KEY_BOOT_STATE = "verified_boot_state";
    private static final String KEY_DEVICE_LOCKED = "device_locked";
    private static final String KEY_BOOT_KEY_HEX = "verified_boot_key_hex";
    private static final String KEY_BOOT_HASH_HEX = "verified_boot_hash_hex";
    private static final String KEY_KEYBOX_B64 = "keybox_b64";

    static final List<String> BOOT_STATE_LABELS = Collections.unmodifiableList(Arrays.asList(
        "0 · Verified (green)",
        "1 · Self-signed (yellow)",
        "2 · Unverified (orange)",
        "3 · Failed (red)"));

    private static final Pattern PROP_KEY = Pattern.compile("^[a-zA-Z0-9_-](?:[a-zA-Z0-9_.-]{0,90}[a-zA-Z0-9_-])?$");
    private static final Pattern HEX_64 = Pattern.compile("^[0-9a-fA-F]{64}$");
    private static final int MAX_VALUE_BYTES = 512;
    private static final int MAX_KEYBOX_XML_BYTES = 96 * 1024;
    private static final String ABSENT_SENTINEL = "\u0000ABSENT\u0000";

    private static final Set<String> MANAGED_BOOT_PROPS = Collections.unmodifiableSet(
        new LinkedHashSet<>(Arrays.asList(
            "ro.boot.verifiedbootstate",
            "ro.boot.flash.locked",
            "ro.boot.vbmeta.device_state",
            "ro.boot.veritymode")));

    private GuestProperties() {}

    static final class TeesimSettings {
        final int verifiedBootState;
        final boolean deviceLocked;
        final String verifiedBootKeyHex;
        final String verifiedBootHashHex;
        final String keyboxB64;

        TeesimSettings(int verifiedBootState, boolean deviceLocked,
                String verifiedBootKeyHex, String verifiedBootHashHex, String keyboxB64) {
            this.verifiedBootState = Math.max(0, Math.min(3, verifiedBootState));
            this.deviceLocked = deviceLocked;
            this.verifiedBootKeyHex = normalizeHex(verifiedBootKeyHex);
            this.verifiedBootHashHex = normalizeHex(verifiedBootHashHex);
            this.keyboxB64 = keyboxB64 == null ? "" : keyboxB64.trim();
        }

        boolean hasCustomKeybox() {
            return keyboxB64.length() >= 16 && !keyboxB64.startsWith("<");
        }

        String summary() {
            String state;
            switch (verifiedBootState) {
                case 0: state = "Verified (green)"; break;
                case 1: state = "Self-signed (yellow)"; break;
                case 2: state = "Unverified (orange)"; break;
                case 3: state = "Failed (red)"; break;
                default: state = "Unverified (orange)"; break;
            }
            return state + " · " + (deviceLocked ? "Locked" : "Unlocked")
                + " · " + (hasCustomKeybox() ? "Custom keybox" : "Default certs");
        }
    }

    // ------------------------------------------------------------------ custom guest properties

    static String getRaw(Context context) {
        return context.getSharedPreferences(PROPS_PREFS, Context.MODE_PRIVATE)
            .getString(KEY_RAW_PROPS, "");
    }

    static void setRaw(Context context, String raw) {
        String text = raw == null ? "" : raw;
        parse(text);  // validate before saving
        context.getSharedPreferences(PROPS_PREFS, Context.MODE_PRIVATE).edit()
            .putString(KEY_RAW_PROPS, text).apply();
    }

    static void clear(Context context) {
        context.getSharedPreferences(PROPS_PREFS, Context.MODE_PRIVATE).edit()
            .remove(KEY_RAW_PROPS).apply();
    }

    static int count(Context context) {
        try {
            return parse(getRaw(context)).size();
        } catch (IllegalArgumentException ignored) {
            return 0;
        }
    }

    static String summary(Context context) {
        int n = count(context);
        if (n == 0) return "Using default guest properties";
        return n == 1 ? "1 custom property override active" : n + " custom property overrides active";
    }

    /**
     * Parse and validate {@code key=value} property override lines. Blank lines
     * and {@code #} comments are ignored.
     */
    static Map<String, String> parse(String text) {
        Map<String, String> overrides = new LinkedHashMap<>();
        if (text == null || text.isEmpty()) return overrides;
        String[] lines = text.split("\n", -1);
        for (int i = 0; i < lines.length; i++) {
            String line = lines[i].replace("\r", "").trim();
            if (line.isEmpty() || line.startsWith("#")) continue;
            int eq = line.indexOf('=');
            if (eq <= 0) {
                throw new IllegalArgumentException("Line " + (i + 1) + ": expected key=value");
            }
            String key = line.substring(0, eq).trim();
            String value = line.substring(eq + 1);
            if (!PROP_KEY.matcher(key).matches() || key.contains("..")) {
                throw new IllegalArgumentException("Line " + (i + 1) + ": invalid property name \"" + key + "\"");
            }
            if (value.indexOf('\0') >= 0 || value.indexOf('\n') >= 0 || value.indexOf('\r') >= 0) {
                throw new IllegalArgumentException("Line " + (i + 1) + ": invalid control character in value");
            }
            if (value.getBytes(StandardCharsets.UTF_8).length > MAX_VALUE_BYTES) {
                throw new IllegalArgumentException("Line " + (i + 1) + ": value for \"" + key + "\" exceeds " + MAX_VALUE_BYTES + " bytes");
            }
            overrides.put(key, value);
        }
        return overrides;
    }

    /**
     * Apply owner-configured property overrides to {@code content} (e.g.
     * {@code pocket-profile.prop}) and cleanly restore/remove any keys that
     * were previously overridden and later deleted by the owner.
     */
    static String apply(Context context, File root, String content) throws IOException {
        Map<String, String> overrides;
        try {
            overrides = parse(getRaw(context));
        } catch (IllegalArgumentException invalid) {
            overrides = Collections.emptyMap();
        }
        return apply(overrides, new File(root, STATE_FILE), content);
    }

    static String apply(Map<String, String> overrides, File stateFile, String content) throws IOException {
        Map<String, String> savedOriginals = readOriginals(stateFile);
        if (overrides.isEmpty() && savedOriginals.isEmpty()) return content;

        String result = content;
        // 1. Restore or remove keys that were previously overridden but are now cleared.
        for (Map.Entry<String, String> entry : savedOriginals.entrySet()) {
            String key = entry.getKey();
            if (overrides.containsKey(key)) continue;
            if (MANAGED_BOOT_PROPS.contains(key)) continue;  // freshly projected by AttestationPreload32
            String original = entry.getValue();
            if (ABSENT_SENTINEL.equals(original)) {
                result = removeProperty(result, key);
            } else {
                result = setProperty(result, key, original);
            }
        }

        // 2. Record original values for active overrides and apply them.
        Map<String, String> nextOriginals = new LinkedHashMap<>();
        for (Map.Entry<String, String> entry : overrides.entrySet()) {
            String key = entry.getKey();
            if (savedOriginals.containsKey(key)) {
                nextOriginals.put(key, savedOriginals.get(key));
            } else {
                String currentVal = findPropertyValue(result, key);
                nextOriginals.put(key, currentVal == null ? ABSENT_SENTINEL : currentVal);
            }
            result = setProperty(result, key, entry.getValue());
        }

        writeOriginals(stateFile, nextOriginals);
        return result;
    }

    private static String findPropertyValue(String source, String key) {
        Pattern p = Pattern.compile("(?m)^" + Pattern.quote(key) + "=(.*)$");
        Matcher m = p.matcher(source);
        return m.find() ? m.group(1) : null;
    }

    private static String setProperty(String source, String key, String value) {
        Pattern p = Pattern.compile("(?m)^" + Pattern.quote(key) + "=.*$");
        String line = key + "=" + value;
        if (p.matcher(source).find()) {
            return p.matcher(source).replaceAll(Matcher.quoteReplacement(line));
        }
        return source + (source.isEmpty() || source.endsWith("\n") ? "" : "\n") + line + "\n";
    }

    private static String removeProperty(String source, String key) {
        StringBuilder out = new StringBuilder();
        for (String line : source.split("\n", -1)) {
            int eq = line.indexOf('=');
            if (eq > 0 && line.substring(0, eq).trim().equals(key)) continue;
            if (out.length() > 0) out.append('\n');
            out.append(line);
        }
        String text = out.toString();
        return text.isEmpty() || text.endsWith("\n") ? text : text + "\n";
    }

    private static Map<String, String> readOriginals(File stateFile) {
        Map<String, String> map = new LinkedHashMap<>();
        if (stateFile == null || !stateFile.isFile()) return map;
        try {
            JSONObject obj = new JSONObject(new String(Files.readAllBytes(stateFile.toPath()), StandardCharsets.UTF_8));
            for (java.util.Iterator<String> it = obj.keys(); it.hasNext(); ) {
                String k = it.next();
                map.put(k, obj.isNull(k) ? ABSENT_SENTINEL : obj.optString(k, ""));
            }
        } catch (IOException | JSONException ignored) {
            // Corrupt/missing state file; treat as empty.
        }
        return map;
    }

    private static void writeOriginals(File stateFile, Map<String, String> originals) throws IOException {
        if (stateFile == null) return;
        if (originals.isEmpty()) {
            Files.deleteIfExists(stateFile.toPath());
            return;
        }
        File parent = stateFile.getParentFile();
        if (parent != null && !parent.isDirectory() && !parent.mkdirs()) {
            throw new IOException("Cannot create " + parent);
        }
        JSONObject obj = new JSONObject();
        try {
            for (Map.Entry<String, String> entry : originals.entrySet()) {
                if (ABSENT_SENTINEL.equals(entry.getValue())) obj.put(entry.getKey(), JSONObject.NULL);
                else obj.put(entry.getKey(), entry.getValue());
            }
        } catch (JSONException error) {
            throw new IOException("Cannot serialize custom property state", error);
        }
        Path staged = new File(stateFile.getPath() + ".new").toPath();
        Files.write(staged, (obj.toString() + "\n").getBytes(StandardCharsets.UTF_8));
        Files.move(staged, stateFile.toPath(), StandardCopyOption.REPLACE_EXISTING);
    }

    // ------------------------------------------------------------------ TEESimulator settings

    static TeesimSettings loadTeesimSettings(Context context, File root) {
        SharedPreferences prefs = context.getSharedPreferences(TEESIM_PREFS, Context.MODE_PRIVATE);
        if (prefs.getBoolean(KEY_CUSTOMIZED, false)) {
            return new TeesimSettings(
                prefs.getInt(KEY_BOOT_STATE, 0),
                prefs.getBoolean(KEY_DEVICE_LOCKED, true),
                prefs.getString(KEY_BOOT_KEY_HEX, ""),
                prefs.getString(KEY_BOOT_HASH_HEX, ""),
                prefs.getString(KEY_KEYBOX_B64, ""));
        }
        if (root != null) {
            File cfg = new File(root, AttestationBackend.TEESIM_CONFIG);
            if (cfg.isFile()) {
                try {
                    return parseTeesimJson(new String(Files.readAllBytes(cfg.toPath()), StandardCharsets.UTF_8));
                } catch (IOException | JSONException ignored) {
                    // Fall through to defaults.
                }
            }
        }
        return new TeesimSettings(0, true, "", "", "");
    }

    static void saveTeesimSettings(Context context, File root, TeesimSettings settings) throws IOException {
        validateHexOrEmpty("Verified boot key", settings.verifiedBootKeyHex);
        validateHexOrEmpty("Verified boot hash", settings.verifiedBootHashHex);
        context.getSharedPreferences(TEESIM_PREFS, Context.MODE_PRIVATE).edit()
            .putBoolean(KEY_CUSTOMIZED, true)
            .putInt(KEY_BOOT_STATE, settings.verifiedBootState)
            .putBoolean(KEY_DEVICE_LOCKED, settings.deviceLocked)
            .putString(KEY_BOOT_KEY_HEX, settings.verifiedBootKeyHex)
            .putString(KEY_BOOT_HASH_HEX, settings.verifiedBootHashHex)
            .putString(KEY_KEYBOX_B64, settings.keyboxB64)
            .apply();
        if (root != null) {
            File cfg = new File(root, AttestationBackend.TEESIM_CONFIG);
            if (cfg.isFile()) {
                writeMergedTeesimJson(cfg, settings);
            }
        }
    }

    static void resetTeesimSettings(Context context, File root) throws IOException {
        context.getSharedPreferences(TEESIM_PREFS, Context.MODE_PRIVATE).edit().clear().apply();
        if (root != null) {
            File cfg = new File(root, AttestationBackend.TEESIM_CONFIG);
            if (cfg.isFile()) {
                writeMergedTeesimJson(cfg, new TeesimSettings(0, true, "", "", ""));
            }
        }
    }

    /**
     * If the owner has customized TEESimulator boot/keybox settings in Manager,
     * project them into {@code pocket-teesim.json} before guest boot.
     */
    static void projectTeesimConfig(Context context, File root) throws IOException {
        SharedPreferences prefs = context.getSharedPreferences(TEESIM_PREFS, Context.MODE_PRIVATE);
        if (!prefs.getBoolean(KEY_CUSTOMIZED, false)) return;
        File cfg = new File(root, AttestationBackend.TEESIM_CONFIG);
        if (!cfg.isFile()) return;
        writeMergedTeesimJson(cfg, loadTeesimSettings(context, root));
    }

    static TeesimSettings parseTeesimJson(String jsonText) throws JSONException {
        JSONObject root = new JSONObject(jsonText);
        JSONObject bootInfo = root.optJSONObject("bootInfo");
        int state = bootInfo != null ? bootInfo.optInt("verifiedBootState", 0) : 0;
        boolean locked = bootInfo == null || bootInfo.optBoolean("deviceLocked", true);
        String keyHex = bootInfo != null ? bootInfo.optString("verifiedBootKey", "") : "";
        String hashHex = bootInfo != null ? bootInfo.optString("verifiedBootHash", "") : "";
        String keybox = "";
        JSONArray profiles = root.optJSONArray("profiles");
        if (profiles != null) {
            for (int i = 0; i < profiles.length(); i++) {
                JSONObject p = profiles.optJSONObject(i);
                if (p == null) continue;
                String kb = p.optString("keyboxB64", "").trim();
                if (kb.length() >= 16 && !kb.startsWith("<")) {
                    keybox = kb;
                    break;
                }
            }
        }
        return new TeesimSettings(state, locked, keyHex, hashHex, keybox);
    }

    static String mergeTeesimJson(String existingJson, TeesimSettings settings) throws JSONException {
        JSONObject root = (existingJson != null && !existingJson.trim().isEmpty())
            ? new JSONObject(existingJson) : new JSONObject();
        if (!root.has("type")) root.put("type", "config");
        if (!root.has("epoch")) root.put("epoch", 1);

        JSONObject bootInfo = root.optJSONObject("bootInfo");
        if (bootInfo == null) {
            bootInfo = new JSONObject();
            root.put("bootInfo", bootInfo);
        }
        bootInfo.put("deviceLocked", settings.deviceLocked);
        bootInfo.put("verifiedBootState", settings.verifiedBootState);
        if (!bootInfo.has("strongBoxAvailable")) bootInfo.put("strongBoxAvailable", false);
        if (!bootInfo.has("attestVersionTee")) bootInfo.put("attestVersionTee", 3);
        if (!bootInfo.has("attestVersionStrongBox")) bootInfo.put("attestVersionStrongBox", 3);
        if (!settings.verifiedBootKeyHex.isEmpty()) {
            bootInfo.put("verifiedBootKey", settings.verifiedBootKeyHex);
        } else {
            bootInfo.remove("verifiedBootKey");
        }
        if (!settings.verifiedBootHashHex.isEmpty()) {
            bootInfo.put("verifiedBootHash", settings.verifiedBootHashHex);
        } else {
            bootInfo.remove("verifiedBootHash");
        }

        JSONArray profiles = root.optJSONArray("profiles");
        if (profiles == null || profiles.length() == 0) {
            profiles = new JSONArray();
            JSONObject profile = new JSONObject();
            profile.put("id", "pocket-owner");
            profile.put("mode", "generation");
            profile.put("securityLevel", 1);
            profiles.put(profile);
            root.put("profiles", profiles);
        }
        JSONObject first = profiles.optJSONObject(0);
        if (first != null) {
            if (settings.hasCustomKeybox()) {
                first.put("keyboxB64", settings.keyboxB64);
            } else {
                first.put("keyboxB64", "<base64 of the owner-supplied keybox.xml — not configured>");
            }
        }
        return root.toString(2) + "\n";
    }

    private static void writeMergedTeesimJson(File cfg, TeesimSettings settings) throws IOException {
        String existing = cfg.isFile() ? new String(Files.readAllBytes(cfg.toPath()), StandardCharsets.UTF_8) : "";
        String merged;
        try {
            merged = mergeTeesimJson(existing, settings);
        } catch (JSONException error) {
            throw new IOException("Invalid pocket-teesim.json: " + error.getMessage(), error);
        }
        Path staged = new File(cfg.getPath() + ".new").toPath();
        Files.write(staged, merged.getBytes(StandardCharsets.UTF_8));
        try {
            android.system.Os.chmod(staged.toString(), 0644);
        } catch (android.system.ErrnoException error) {
            throw new IOException("Cannot chmod " + staged, error);
        }
        Files.move(staged, cfg.toPath(), StandardCopyOption.REPLACE_EXISTING);
    }

    /** Validate a user-imported {@code keybox.xml} and return its base64 encoding. */
    static String validateAndEncodeKeyboxXml(byte[] xmlBytes) {
        if (xmlBytes == null || xmlBytes.length == 0) {
            throw new IllegalArgumentException("Keybox file is empty");
        }
        if (xmlBytes.length > MAX_KEYBOX_XML_BYTES) {
            throw new IllegalArgumentException("Keybox file exceeds " + (MAX_KEYBOX_XML_BYTES / 1024) + " KiB limit");
        }
        String xml = new String(xmlBytes, StandardCharsets.UTF_8);
        if (!xml.contains("<Key") || !xml.contains("<PrivateKey") || !xml.contains("<Certificate")
                || !xml.contains("-----BEGIN ")) {
            throw new IllegalArgumentException("File does not look like an Android PEM keybox.xml");
        }
        return encodeBase64(xmlBytes);
    }

    static void validateHexOrEmpty(String label, String hex) {
        if (hex == null || hex.isEmpty()) return;
        if (!HEX_64.matcher(hex).matches()) {
            throw new IllegalArgumentException(label + " must be empty or exactly 64 hex characters (32 bytes)");
        }
    }

    private static String normalizeHex(String hex) {
        return hex == null ? "" : hex.trim().toLowerCase(Locale.ROOT);
    }

    static String encodeBase64(byte[] data) {
        final char[] table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/".toCharArray();
        StringBuilder out = new StringBuilder(((data.length + 2) / 3) * 4);
        for (int i = 0; i < data.length; i += 3) {
            int b0 = data[i] & 0xff;
            int b1 = (i + 1 < data.length) ? (data[i + 1] & 0xff) : 0;
            int b2 = (i + 2 < data.length) ? (data[i + 2] & 0xff) : 0;
            int triple = (b0 << 16) | (b1 << 8) | b2;
            out.append(table[(triple >>> 18) & 0x3f]);
            out.append(table[(triple >>> 12) & 0x3f]);
            out.append(i + 1 < data.length ? table[(triple >>> 6) & 0x3f] : '=');
            out.append(i + 2 < data.length ? table[triple & 0x3f] : '=');
        }
        return out.toString();
    }
}
