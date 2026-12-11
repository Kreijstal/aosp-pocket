// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.guest;

import android.os.Looper;
import android.security.keystore.KeyProperties;
import android.security.keystore.KeyProtection;
import android.system.Os;
import android.util.Base64;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.security.KeyStore;
import java.util.Arrays;
import javax.crypto.Cipher;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;
import javax.crypto.spec.SecretKeySpec;
import org.json.JSONObject;

/** Temporary AES keys exercise persistence independently of credential-encrypted data. */
public final class KeymasterRestartProbe32 {
    private static final String PREFIX = "pocket-restart-regression-";
    private static final String FILE = "/data/local/tmp/pocket-keymaster-restart.json";
    private static final byte[] CANARY = "Pocket key persistence canary".getBytes(StandardCharsets.UTF_8);

    private static String encode(byte[] value) { return Base64.encodeToString(value, Base64.NO_WRAP); }
    private static byte[] decode(String value) { return Base64.decode(value, Base64.DEFAULT); }

    private static JSONObject failure(Throwable error) throws Exception {
        JSONObject result = new JSONObject().put("class", error.getClass().getName());
        for (Throwable cause = error; cause != null; cause = cause.getCause()) {
            try {
                result.put("keymasterError", cause.getClass().getMethod("getErrorCode").invoke(cause));
            } catch (ReflectiveOperationException ignored) { }
        }
        return result;
    }

    private static JSONObject create(KeyStore store, String name, boolean critical) throws Exception {
        String alias = PREFIX + name;
        store.deleteEntry(alias);
        KeyProtection.Builder builder = new KeyProtection.Builder(
                KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE);
        if (critical) builder.getClass().getMethod("setCriticalToDeviceEncryption", boolean.class).invoke(builder, true);
        byte[] material = new byte[32];
        new java.security.SecureRandom().nextBytes(material);
        try {
            store.setEntry(alias, new KeyStore.SecretKeyEntry(new SecretKeySpec(material, "AES")), builder.build());
        } finally {
            Arrays.fill(material, (byte) 0);
        }
        Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
        cipher.init(Cipher.ENCRYPT_MODE, (SecretKey) store.getKey(alias, null));
        return new JSONObject().put("alias", alias).put("iv", encode(cipher.getIV()))
                .put("ciphertext", encode(cipher.doFinal(CANARY)));
    }

    private static JSONObject check(KeyStore store, JSONObject saved) throws Exception {
        try {
            Cipher cipher = Cipher.getInstance("AES/GCM/NoPadding");
            cipher.init(Cipher.DECRYPT_MODE, (SecretKey) store.getKey(saved.getString("alias"), null),
                    new GCMParameterSpec(128, decode(saved.getString("iv"))));
            boolean matches = Arrays.equals(CANARY, cipher.doFinal(decode(saved.getString("ciphertext"))));
            return new JSONObject().put("passed", matches);
        } catch (Exception error) {
            return failure(error).put("passed", false);
        }
    }

    public static void main(String[] args) {
        try {
            if (args.length != 1 || Os.getuid() != 0) throw new IllegalArgumentException("Owner entry required");
            Os.setgid(1000); Os.setuid(1000); Looper.prepareMainLooper();
            Class<?> activity = Class.forName("android.app.ActivityThread");
            activity.getMethod("systemMain").invoke(null);
            Class.forName("android.security.keystore2.AndroidKeyStoreProvider")
                    .getMethod("install").invoke(null);
            KeyStore store = KeyStore.getInstance("AndroidKeyStore"); store.load(null);
            JSONObject result = new JSONObject();
            if (args[0].equals("create")) {
                JSONObject saved = new JSONObject().put("ordinary", create(store, "ordinary", false));
                try {
                    saved.put("critical", create(store, "critical", true));
                    result.put("criticalAccepted", true);
                } catch (Exception error) {
                    result.put("criticalAccepted", false).put("criticalError", failure(error));
                }
                Files.write(Paths.get(FILE), saved.toString().getBytes(StandardCharsets.UTF_8));
                result.put("ordinary", check(store, saved.getJSONObject("ordinary")));
                if (saved.has("critical")) result.put("critical", check(store, saved.getJSONObject("critical")));
            } else if (args[0].equals("check")) {
                JSONObject saved = new JSONObject(new String(Files.readAllBytes(Paths.get(FILE)), StandardCharsets.UTF_8));
                result.put("ordinary", check(store, saved.getJSONObject("ordinary")));
                if (saved.has("critical")) result.put("critical", check(store, saved.getJSONObject("critical")));
            } else if (args[0].equals("cleanup")) {
                store.deleteEntry(PREFIX + "ordinary"); store.deleteEntry(PREFIX + "critical");
                Files.deleteIfExists(Paths.get(FILE)); result.put("cleaned", true);
            } else throw new IllegalArgumentException("Unknown operation");
            System.out.println("KEYMASTER_RESTART_RESULT " + result); System.exit(0);
        } catch (Throwable error) {
            error.printStackTrace(); System.exit(1);
        }
    }
}
