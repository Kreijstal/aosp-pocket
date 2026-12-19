// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.content.ClipData;
import android.os.IBinder;
import android.system.Os;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.Base64;

/**
 * Guest-side clipboard helper invoked explicitly by Pocket Manager over app_process.
 * Runs as guest shell UID (2000 / com.android.shell) so ClipboardService permits
 * explicit owner-initiated reads and writes without background polling or sync.
 */
public final class GuestClipboardHelper {
    static final String CALLING_PACKAGE = "com.android.shell";
    static final String PREFIX_B64 = "POCKET_CLIPBOARD_B64 ";
    static final String MARKER_EMPTY = "POCKET_CLIPBOARD_EMPTY";
    static final String MARKER_LOCKED = "POCKET_CLIPBOARD_LOCKED";
    static final String PREFIX_OK = "POCKET_CLIPBOARD_OK ";
    static final int MAX_BYTES = 512 * 1024;

    private static Object clipboardService() throws Exception {
        IBinder binder = (IBinder) Class.forName("android.os.ServiceManager")
            .getMethod("getService", String.class)
            .invoke(null, "clipboard");
        if (binder == null) throw new IOException("Guest clipboard service is unavailable");
        Object service = Class.forName("android.content.IClipboard$Stub")
            .getMethod("asInterface", IBinder.class)
            .invoke(null, binder);
        if (service == null) throw new IOException("Guest clipboard interface is unavailable");
        return service;
    }

    private static ClipData getPrimaryClip(Object service) throws Exception {
        for (Method method : service.getClass().getMethods()) {
            if (!method.getName().equals("getPrimaryClip")) continue;
            Class<?>[] params = method.getParameterTypes();
            if (params.length == 1 && params[0] == String.class) {
                return (ClipData) method.invoke(service, CALLING_PACKAGE);
            }
            if (params.length == 2 && params[0] == String.class && params[1] == int.class) {
                return (ClipData) method.invoke(service, CALLING_PACKAGE, 0);
            }
            if (params.length == 3 && params[0] == String.class && params[1] == String.class
                    && params[2] == int.class) {
                return (ClipData) method.invoke(service, CALLING_PACKAGE, null, 0);
            }
            if (params.length == 4 && params[0] == String.class && params[1] == String.class
                    && params[2] == int.class && params[3] == int.class) {
                return (ClipData) method.invoke(service, CALLING_PACKAGE, null, 0, 0);
            }
        }
        throw new IOException("Unsupported guest IClipboard.getPrimaryClip signature");
    }

    private static void setPrimaryClip(Object service, ClipData clip) throws Exception {
        for (Method method : service.getClass().getMethods()) {
            if (!method.getName().equals("setPrimaryClip")) continue;
            Class<?>[] params = method.getParameterTypes();
            if (params.length == 2 && params[0] == ClipData.class && params[1] == String.class) {
                method.invoke(service, clip, CALLING_PACKAGE);
                return;
            }
            if (params.length == 3 && params[0] == ClipData.class && params[1] == String.class
                    && params[2] == int.class) {
                method.invoke(service, clip, CALLING_PACKAGE, 0);
                return;
            }
            if (params.length == 4 && params[0] == ClipData.class && params[1] == String.class
                    && params[2] == String.class && params[3] == int.class) {
                method.invoke(service, clip, CALLING_PACKAGE, null, 0);
                return;
            }
            if (params.length == 5 && params[0] == ClipData.class && params[1] == String.class
                    && params[2] == String.class && params[3] == int.class && params[4] == int.class) {
                method.invoke(service, clip, CALLING_PACKAGE, null, 0, 0);
                return;
            }
        }
        throw new IOException("Unsupported guest IClipboard.setPrimaryClip signature");
    }

    private static boolean isDeviceLocked() {
        try {
            IBinder binder = (IBinder) Class.forName("android.os.ServiceManager")
                .getMethod("getService", String.class)
                .invoke(null, "trust");
            if (binder == null) return false;
            Object trust = Class.forName("android.app.trust.ITrustManager$Stub")
                .getMethod("asInterface", IBinder.class)
                .invoke(null, binder);
            if (trust == null) return false;
            for (Method method : trust.getClass().getMethods()) {
                if (!method.getName().equals("isDeviceLocked")) continue;
                Class<?>[] params = method.getParameterTypes();
                if (params.length == 1 && params[0] == int.class) {
                    return Boolean.TRUE.equals(method.invoke(trust, 0));
                }
                if (params.length == 2 && params[0] == int.class && params[1] == int.class) {
                    return Boolean.TRUE.equals(method.invoke(trust, 0, 0));
                }
            }
        } catch (Throwable ignored) { }
        return false;
    }

    private static byte[] readStdinBounded() throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buffer = new byte[8192];
        int read;
        while ((read = System.in.read(buffer)) != -1) {
            if (out.size() + read > MAX_BYTES) {
                throw new IOException("Clipboard text exceeds " + (MAX_BYTES / 1024) + " KiB limit");
            }
            out.write(buffer, 0, read);
        }
        return out.toByteArray();
    }

    public static void main(String[] args) {
        try {
            if (args.length != 1 || (!"get".equals(args[0]) && !"set".equals(args[0]))) {
                throw new IllegalArgumentException("Usage: GuestClipboardHelper <get|set>");
            }
            byte[] incoming = "set".equals(args[0]) ? readStdinBounded() : null;
            if (Os.getuid() == 0) {
                Os.setgid(2000);
                Os.setuid(2000);
            }
            Object service = clipboardService();
            if ("get".equals(args[0])) {
                ClipData clip = getPrimaryClip(service);
                if (clip == null && isDeviceLocked()) {
                    System.out.println(MARKER_LOCKED);
                    System.out.flush();
                    System.exit(0);
                }
                String text = null;
                if (clip != null && clip.getItemCount() > 0) {
                    ClipData.Item item = clip.getItemAt(0);
                    if (item.getText() != null) text = item.getText().toString();
                    else if (item.getHtmlText() != null) text = item.getHtmlText();
                    else if (item.getUri() != null) text = item.getUri().toString();
                }
                if (text == null || text.isEmpty()) {
                    System.out.println(MARKER_EMPTY);
                } else {
                    byte[] utf8 = text.getBytes(StandardCharsets.UTF_8);
                    if (utf8.length > MAX_BYTES) {
                        throw new IOException("Guest clipboard exceeds " + (MAX_BYTES / 1024) + " KiB limit");
                    }
                    System.out.println(PREFIX_B64 + Base64.getEncoder().encodeToString(utf8));
                }
            } else {
                String text = new String(incoming, StandardCharsets.UTF_8);
                setPrimaryClip(service, ClipData.newPlainText("Pocket clipboard", text));
                System.out.println(PREFIX_OK + incoming.length);
            }
            System.out.flush();
            System.exit(0);
        } catch (Throwable error) {
            while (error instanceof InvocationTargetException && error.getCause() != null) {
                error = error.getCause();
            }
            System.err.println("POCKET_CLIPBOARD_ERROR " + error.getClass().getSimpleName()
                + (error.getMessage() == null ? "" : ": " + error.getMessage()));
            System.exit(1);
        }
    }
}
