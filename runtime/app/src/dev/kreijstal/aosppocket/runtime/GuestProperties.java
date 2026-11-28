// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.content.Context;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.json.JSONException;
import org.json.JSONObject;

/** Owner-configured startup property defaults for direct Android guests. */
final class GuestProperties {
    private static final String PROPS_PREFS = "guest-properties";
    private static final String KEY_RAW_PROPS = "raw_overrides";
    private static final String STATE_FILE = "system/etc/.pocket-custom-props";
    private static final Pattern PROP_KEY = Pattern.compile("^[a-zA-Z0-9_-](?:[a-zA-Z0-9_.-]{0,90}[a-zA-Z0-9_-])?$");
    private static final int MAX_VALUE_BYTES = 91;
    private static final String ABSENT_SENTINEL = "\u0000ABSENT\u0000";

    private GuestProperties() {}

    private static boolean editable(String key) {
        return (key.startsWith("debug.") || key.startsWith("persist."))
            && PROP_KEY.matcher(key).matches() && !key.contains("..");
    }

    private static boolean hasControlCharacters(String value) {
        return value.indexOf('\0') >= 0 || value.indexOf('\n') >= 0 || value.indexOf('\r') >= 0;
    }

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
        return n == 1 ? "1 custom startup default saved" : n + " custom startup defaults saved";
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
            String line = lines[i].trim();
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
            if (!editable(key)) {
                throw new IllegalArgumentException("Line " + (i + 1) + ": use a debug.* or persist.* property");
            }
            if (hasControlCharacters(value)) {
                throw new IllegalArgumentException("Line " + (i + 1) + ": invalid control character in value");
            }
            if (value.getBytes(StandardCharsets.UTF_8).length > MAX_VALUE_BYTES) {
                throw new IllegalArgumentException("Line " + (i + 1) + ": value for \"" + key + "\" exceeds " + MAX_VALUE_BYTES + " bytes");
            }
            overrides.put(key, value);
        }
        return overrides;
    }

    static void write(Context context, File root, File profile, File next, String content)
            throws IOException {
        Map<String, String> overrides;
        try {
            overrides = parse(getRaw(context));
        } catch (IllegalArgumentException invalid) {
            overrides = Collections.emptyMap();
        }
        write(overrides, new File(root, STATE_FILE), profile, next, content);
    }

    static void write(Map<String, String> overrides, File stateFile, File profile, File next,
            String content) throws IOException {
        Map<String, String> saved = readOriginals(stateFile);
        String projected = content;
        for (Map.Entry<String, String> entry : saved.entrySet()) {
            String key = entry.getKey();
            if (overrides.containsKey(key)) continue;
            String original = entry.getValue();
            projected = ABSENT_SENTINEL.equals(original) ? removeProperty(projected, key)
                : setProperty(projected, key, original);
        }

        Map<String, String> active = new LinkedHashMap<>();
        for (Map.Entry<String, String> entry : overrides.entrySet()) {
            String key = entry.getKey();
            if (!editable(key) || hasControlCharacters(entry.getValue())) continue;
            String original = saved.get(key);
            if (original == null) original = findPropertyValue(projected, key);
            active.put(key, original == null ? ABSENT_SENTINEL : original);
            projected = setProperty(projected, key, entry.getValue());
        }

        // Keep the original values available if writing the profile has to be retried.
        if (!saved.keySet().containsAll(active.keySet())) {
            Map<String, String> pending = new LinkedHashMap<>(saved);
            pending.putAll(active);
            writeOriginals(stateFile, pending);
        }
        Files.write(next.toPath(), projected.getBytes(StandardCharsets.UTF_8));
        Files.move(next.toPath(), profile.toPath(), StandardCopyOption.ATOMIC_MOVE,
            StandardCopyOption.REPLACE_EXISTING);
        if (!active.keySet().containsAll(saved.keySet())) writeOriginals(stateFile, active);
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
                if (!editable(k)) continue;
                if (obj.isNull(k)) {
                    map.put(k, ABSENT_SENTINEL);
                } else {
                    String original = obj.optString(k, "");
                    if (!hasControlCharacters(original)) map.put(k, original);
                }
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
        Files.move(staged, stateFile.toPath(), StandardCopyOption.ATOMIC_MOVE,
            StandardCopyOption.REPLACE_EXISTING);
    }
}
