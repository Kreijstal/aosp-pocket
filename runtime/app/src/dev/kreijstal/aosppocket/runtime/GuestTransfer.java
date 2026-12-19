// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.system.Os;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.*;
import java.util.concurrent.TimeUnit;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import java.util.zip.ZipOutputStream;

/**
 * Explicit owner-initiated file and clipboard transfer across the host/guest boundary.
 * Never performs background polling or requires host external-storage permissions.
 */
final class GuestTransfer {
    static final String ROOT_DIR = "/sdcard";
    static final String DEFAULT_DIR = "/sdcard/Download";
    static final int MAX_CLIPBOARD_BYTES = GuestClipboardHelper.MAX_BYTES;
    static final long MAX_FILE_BYTES = 4L * 1024 * 1024 * 1024;
    private static final int IO_BUFFER_BYTES = 64 * 1024;
    private static final int MAX_LIST_BYTES = 2 * 1024 * 1024;
    private static final int MAX_ERROR_BYTES = 64 * 1024;
    private static final String HELPER_GUEST_PATH = "/tmp/pocket-transfer-tools.jar";
    private static final Object HELPER_LOCK = new Object();

    interface Progress {
        void onProgress(long transferredBytes, long totalBytes);
    }

    static final class Entry {
        final String name;
        final String path;
        final boolean directory;
        final long size;
        final long modifiedSeconds;

        Entry(String name, String path, boolean directory, long size, long modifiedSeconds) {
            this.name = name;
            this.path = path;
            this.directory = directory;
            this.size = size;
            this.modifiedSeconds = modifiedSeconds;
        }
    }

    private static final String LIST_SCRIPT =
        "dir=\"$1\"\n"
        + "if [ ! -e /sdcard ] || [ ! -r /sdcard ] || [ ! -x /sdcard ]; then echo POCKET_XFER_LOCKED >&2; exit 3; fi\n"
        + "if [ \"$dir\" = \"/sdcard/Download\" ] && [ ! -e \"$dir\" ]; then mkdir -p \"$dir\" 2>/dev/null || true; fi\n"
        + "if [ ! -d \"$dir\" ]; then echo \"Directory does not exist: $dir\" >&2; exit 2; fi\n"
        + "if [ ! -r \"$dir\" ] || [ ! -x \"$dir\" ]; then echo POCKET_XFER_LOCKED >&2; exit 3; fi\n"
        + "root_real=$(readlink -f /sdcard 2>/dev/null || echo /sdcard)\n"
        + "dir_real=$(readlink -f \"$dir\" 2>/dev/null || printf '%s' \"$dir\")\n"
        + "case \"$dir_real\" in \"$root_real\"|\"$root_real\"/*) ;; *) echo \"Path escapes /sdcard\" >&2; exit 2 ;; esac\n"
        + "for p in \"$dir\"/*; do\n"
        + "  [ -e \"$p\" ] || continue\n"
        + "  [ -L \"$p\" ] && continue\n"
        + "  base=${p##*/}\n"
        + "  if [ -d \"$p\" ]; then\n"
        + "    k=d; s=0; m=$(stat -c '%Y' \"$p\" 2>/dev/null || echo 0)\n"
        + "  elif [ -f \"$p\" ]; then\n"
        + "    k=f; info=$(stat -c '%s %Y' \"$p\" 2>/dev/null || echo '0 0'); s=${info%% *}; m=${info#* }\n"
        + "  else\n"
        + "    continue\n"
        + "  fi\n"
        + "  printf '%s\\0%s\\0%s\\0%s\\0' \"$k\" \"$s\" \"$m\" \"$base\"\n"
        + "done\n";

    private static final String SEND_SCRIPT =
        "set -e\n"
        + "dir=\"$1\"; stem=\"$2\"; ext=\"$3\"\n"
        + "if [ ! -e /sdcard ] || [ ! -r /sdcard ] || [ ! -x /sdcard ]; then echo POCKET_XFER_LOCKED >&2; exit 3; fi\n"
        + "mkdir -p \"$dir\"\n"
        + "if [ ! -w \"$dir\" ]; then echo POCKET_XFER_LOCKED >&2; exit 3; fi\n"
        + "root_real=$(readlink -f /sdcard 2>/dev/null || echo /sdcard)\n"
        + "dir_real=$(readlink -f \"$dir\" 2>/dev/null || printf '%s' \"$dir\")\n"
        + "case \"$dir_real\" in \"$root_real\"|\"$root_real\"/*) ;; *) echo \"Destination escapes /sdcard\" >&2; exit 2 ;; esac\n"
        + "dest=\"$dir/$stem$ext\"\n"
        + "n=1\n"
        + "while [ -e \"$dest\" ] || [ -L \"$dest\" ]; do\n"
        + "  if [ \"$n\" -gt 999 ]; then echo \"Too many files with the same name\" >&2; exit 2; fi\n"
        + "  dest=\"$dir/$stem ($n)$ext\"\n"
        + "  n=$((n + 1))\n"
        + "done\n"
        + "tmp=\"$dir/.pocket-xfer-$$.tmp\"\n"
        + "trap 'rm -f \"$tmp\"' EXIT\n"
        + "cat > \"$tmp\"\n"
        + "owner=$(stat -c '%u:%g' \"$dir\" 2>/dev/null || true)\n"
        + "if [ -n \"$owner\" ]; then chown \"$owner\" \"$tmp\" 2>/dev/null || true; fi\n"
        + "chmod 0664 \"$tmp\" 2>/dev/null || true\n"
        + "mv \"$tmp\" \"$dest\"\n"
        + "trap - EXIT\n"
        + "printf 'POCKET_XFER_SAVED\\t%s\\n' \"$dest\"\n";

    private static final String PULL_SCRIPT =
        "set -e\n"
        + "src=\"$1\"\n"
        + "if [ ! -e /sdcard ] || [ ! -r /sdcard ] || [ ! -x /sdcard ]; then echo POCKET_XFER_LOCKED >&2; exit 3; fi\n"
        + "if [ -L \"$src\" ] || [ ! -f \"$src\" ]; then echo \"Not a regular file\" >&2; exit 2; fi\n"
        + "if [ ! -r \"$src\" ]; then echo POCKET_XFER_LOCKED >&2; exit 3; fi\n"
        + "root_real=$(readlink -f /sdcard 2>/dev/null || echo /sdcard)\n"
        + "src_real=$(readlink -f \"$src\" 2>/dev/null || printf '%s' \"$src\")\n"
        + "case \"$src_real\" in \"$root_real\"/*) ;; *) echo \"Source escapes /sdcard\" >&2; exit 2 ;; esac\n"
        + "exec /system/bin/cat -- \"$src\"\n";

    static String normalizeGuestDir(String path) throws IOException {
        if (path == null || path.trim().isEmpty()) return DEFAULT_DIR;
        String candidate = path.trim();
        for (int i = 0; i < candidate.length(); i++) {
            char c = candidate.charAt(i);
            if (c == '\0' || c == '\r' || c == '\n') throw new IOException("Invalid guest path");
        }
        String[] parts = candidate.split("/");
        List<String> clean = new ArrayList<>();
        for (String part : parts) {
            if (part.isEmpty()) continue;
            if (".".equals(part) || "..".equals(part)) throw new IOException("Path traversal is not allowed");
            clean.add(part);
        }
        if (clean.isEmpty() || !"sdcard".equals(clean.get(0))) {
            throw new IOException("Guest path must stay inside /sdcard");
        }
        StringBuilder out = new StringBuilder();
        for (String part : clean) out.append('/').append(part);
        return out.toString();
    }

    static String parentGuestDir(String dir) throws IOException {
        String normalized = normalizeGuestDir(dir);
        if (ROOT_DIR.equals(normalized)) return null;
        int slash = normalized.lastIndexOf('/');
        if (slash <= 0) return null;
        String parent = normalized.substring(0, slash);
        return parent.startsWith(ROOT_DIR) ? parent : null;
    }

    static String joinGuestPath(String dir, String name) throws IOException {
        String normalized = normalizeGuestDir(dir);
        if (name == null || name.isEmpty() || ".".equals(name) || "..".equals(name)) {
            throw new IOException("Invalid guest filename");
        }
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if (c == '/' || c == '\\' || c == '\0' || c == '\r' || c == '\n') {
                throw new IOException("Invalid guest filename");
            }
        }
        return normalized + "/" + name;
    }

    static String sanitizeFileName(String raw) {
        String base = raw == null ? "" : raw;
        int slash = Math.max(base.lastIndexOf('/'), base.lastIndexOf('\\'));
        if (slash >= 0) base = base.substring(slash + 1);
        StringBuilder cleaned = new StringBuilder(base.length());
        for (int i = 0; i < base.length(); i++) {
            char c = base.charAt(i);
            if (c < 0x20 || c == 0x7f) continue;
            if ("<>:\"|?*".indexOf(c) >= 0) cleaned.append('_');
            else cleaned.append(c);
        }
        String name = cleaned.toString().trim();
        while (name.startsWith(".")) name = name.substring(1).trim();
        while (name.endsWith(".")) name = name.substring(0, name.length() - 1).trim();
        if (name.isEmpty()) return "transferred-file";
        if (name.length() > 180) {
            String[] split = splitStemAndExtension(name);
            String ext = split[1].length() <= 24 ? split[1] : "";
            int maxStem = Math.max(1, 180 - ext.length());
            String stem = split[0].length() > maxStem ? split[0].substring(0, maxStem).trim() : split[0];
            name = (stem.isEmpty() ? "file" : stem) + ext;
        }
        return name;
    }

    static String[] splitStemAndExtension(String fileName) {
        int dot = fileName.lastIndexOf('.');
        if (dot > 0 && dot < fileName.length() - 1 && fileName.length() - dot <= 24) {
            return new String[]{fileName.substring(0, dot), fileName.substring(dot)};
        }
        return new String[]{fileName, ""};
    }

    static List<Entry> parseListing(byte[] rawBytes, String dir) throws IOException {
        String normalizedDir = normalizeGuestDir(dir);
        List<Entry> entries = new ArrayList<>();
        if (rawBytes == null || rawBytes.length == 0) return entries;
        List<String> fields = new ArrayList<>();
        int start = 0;
        for (int i = 0; i < rawBytes.length; i++) {
            if (rawBytes[i] == 0) {
                fields.add(new String(rawBytes, start, i - start, StandardCharsets.UTF_8));
                start = i + 1;
            }
        }
        for (int i = 0; i + 3 < fields.size(); i += 4) {
            String kind = fields.get(i);
            String sizeText = fields.get(i + 1);
            String mtimeText = fields.get(i + 2);
            String name = fields.get(i + 3);
            if ((!"d".equals(kind) && !"f".equals(kind)) || name.isEmpty()
                    || ".".equals(name) || "..".equals(name)
                    || name.indexOf('/') >= 0 || name.indexOf('\0') >= 0) {
                continue;
            }
            long size = parseLongOrZero(sizeText);
            long mtime = parseLongOrZero(mtimeText);
            entries.add(new Entry(name, normalizedDir + "/" + name, "d".equals(kind), size, mtime));
        }
        entries.sort((a, b) -> {
            if (a.directory != b.directory) return a.directory ? -1 : 1;
            return a.name.compareToIgnoreCase(b.name);
        });
        return entries;
    }

    static String parseSavedPath(String stdout) throws IOException {
        if (stdout != null) {
            for (String line : stdout.split("\n")) {
                if (line.startsWith("POCKET_XFER_SAVED\t")) {
                    String path = line.substring("POCKET_XFER_SAVED\t".length()).trim();
                    if (path.startsWith(ROOT_DIR + "/")) return path;
                }
            }
        }
        throw new IOException("Guest did not confirm saved file path");
    }

    static String parseClipboardGetOutput(String stdout) throws IOException {
        if (stdout != null) {
            for (String line : stdout.split("\n")) {
                String trimmed = line.trim();
                if (GuestClipboardHelper.MARKER_LOCKED.equals(trimmed)) {
                    throw new IOException("Guest screen is locked. Unlock Android to read its clipboard.");
                }
                if (GuestClipboardHelper.MARKER_EMPTY.equals(trimmed)) return null;
                if (trimmed.startsWith(GuestClipboardHelper.PREFIX_B64)) {
                    String encoded = trimmed.substring(GuestClipboardHelper.PREFIX_B64.length()).trim();
                    try {
                        byte[] decoded = Base64.getDecoder().decode(encoded);
                        return new String(decoded, StandardCharsets.UTF_8);
                    } catch (IllegalArgumentException bad) {
                        throw new IOException("Guest clipboard response was corrupted", bad);
                    }
                }
            }
        }
        throw new IOException("Guest clipboard returned no result");
    }

    static String encodeFileUriPath(String path) {
        byte[] bytes = path.getBytes(StandardCharsets.UTF_8);
        StringBuilder out = new StringBuilder(bytes.length + 16);
        for (byte raw : bytes) {
            int b = raw & 0xff;
            if ((b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9')
                    || b == '/' || b == '-' || b == '_' || b == '.' || b == '~') {
                out.append((char) b);
            } else {
                out.append(String.format(Locale.ROOT, "%%%02X", b));
            }
        }
        return out.toString();
    }

    static String formatSize(long bytes) {
        if (bytes < 0) return "0 B";
        if (bytes < 1024) return bytes + " B";
        if (bytes < 1024L * 1024) return String.format(Locale.ROOT, "%.1f KB", bytes / 1024.0);
        if (bytes < 1024L * 1024 * 1024) return String.format(Locale.ROOT, "%.1f MB", bytes / (1024.0 * 1024.0));
        return String.format(Locale.ROOT, "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    }

    private static long parseLongOrZero(String text) {
        try { return Long.parseLong(text.trim()); }
        catch (NumberFormatException ignored) { return 0; }
    }

    static String resolveDisplayName(Context context, Uri uri) {
        String name = null;
        try (Cursor cursor = context.getContentResolver().query(
                uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0) name = cursor.getString(idx);
            }
        } catch (RuntimeException ignored) { }
        if (name == null || name.trim().isEmpty()) {
            name = uri.getLastPathSegment();
        }
        return sanitizeFileName(name);
    }

    static long resolveSize(Context context, Uri uri) {
        try (Cursor cursor = context.getContentResolver().query(
                uri, new String[]{OpenableColumns.SIZE}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int idx = cursor.getColumnIndex(OpenableColumns.SIZE);
                if (idx >= 0 && !cursor.isNull(idx)) return cursor.getLong(idx);
            }
        } catch (RuntimeException ignored) { }
        return -1;
    }

    private static IOException describeFailure(int exitCode, String stderr, String fallback) {
        String text = stderr == null ? "" : stderr.trim();
        if (exitCode == 3 || text.contains("POCKET_XFER_LOCKED") || text.contains("Permission denied")) {
            return new IOException("Guest storage is locked. Unlock Android first.");
        }
        if (text.contains("POCKET_CLIPBOARD_ERROR ")) {
            int pos = text.indexOf("POCKET_CLIPBOARD_ERROR ");
            String line = text.substring(pos + "POCKET_CLIPBOARD_ERROR ".length()).split("\n", 2)[0].trim();
            if (!line.isEmpty()) return new IOException(line);
        }
        if (!text.isEmpty()) {
            if (text.length() > 300) text = text.substring(text.length() - 300);
            return new IOException(text);
        }
        return new IOException(fallback + " (exit " + exitCode + ")");
    }

    private static byte[] readBounded(InputStream in, int maxBytes) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buffer = new byte[8192];
        int n;
        while ((n = in.read(buffer)) != -1) {
            int allowed = Math.min(n, maxBytes - out.size());
            if (allowed > 0) out.write(buffer, 0, allowed);
        }
        return out.toByteArray();
    }

    private static Thread startDrainThread(InputStream in, ByteArrayOutputStream sink, int maxBytes) {
        Thread thread = new Thread(() -> {
            byte[] buffer = new byte[4096];
            try {
                int n;
                while ((n = in.read(buffer)) != -1) {
                    int allowed = Math.min(n, maxBytes - sink.size());
                    if (allowed > 0) sink.write(buffer, 0, allowed);
                }
            } catch (IOException ignored) { }
        }, "PocketTransferDrain");
        thread.start();
        return thread;
    }

    static List<Entry> listDirectory(File root, int sdk, String dir) throws IOException, InterruptedException {
        String normalized = normalizeGuestDir(dir);
        Process process = DirectImage.admin(root, "/", Arrays.asList("/system/bin/sh", "-c", LIST_SCRIPT, "--", normalized));
        ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
        Thread errDrain = startDrainThread(process.getErrorStream(), errBuf, MAX_ERROR_BYTES);
        try {
            process.getOutputStream().close();
            byte[] outBytes = readBounded(process.getInputStream(), MAX_LIST_BYTES);
            if (!process.waitFor(20, TimeUnit.SECONDS)) {
                throw new IOException("Timed out listing guest directory");
            }
            errDrain.join(2000);
            if (process.exitValue() != 0) {
                throw describeFailure(process.exitValue(), new String(errBuf.toByteArray(), StandardCharsets.UTF_8),
                    "Cannot list guest directory");
            }
            return parseListing(outBytes, normalized);
        } finally {
            if (process.isAlive()) process.destroyForcibly();
        }
    }

    static String sendFile(Context context, File root, int sdk, Uri sourceUri, String targetDir,
            String displayName, long totalBytes, Progress progress) throws IOException, InterruptedException {
        String normalizedDir = normalizeGuestDir(targetDir);
        String cleanName = sanitizeFileName(displayName);
        String[] parts = splitStemAndExtension(cleanName);
        Process process = DirectImage.admin(root, "/",
            Arrays.asList("/system/bin/sh", "-c", SEND_SCRIPT, "--", normalizedDir, parts[0], parts[1]));
        ByteArrayOutputStream outBuf = new ByteArrayOutputStream();
        ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
        Thread outDrain = startDrainThread(process.getInputStream(), outBuf, MAX_ERROR_BYTES);
        Thread errDrain = startDrainThread(process.getErrorStream(), errBuf, MAX_ERROR_BYTES);
        IOException writeFailure = null;
        try {
            try (InputStream in = context.getContentResolver().openInputStream(sourceUri);
                 OutputStream out = process.getOutputStream()) {
                if (in == null) throw new IOException("Cannot open selected host file");
                byte[] buffer = new byte[IO_BUFFER_BYTES];
                long transferred = 0;
                int n;
                while ((n = in.read(buffer)) != -1) {
                    if (Thread.currentThread().isInterrupted()) throw new InterruptedIOException("Transfer cancelled");
                    transferred += n;
                    if (transferred > MAX_FILE_BYTES) throw new IOException("File exceeds 4 GiB transfer limit");
                    out.write(buffer, 0, n);
                    if (progress != null) progress.onProgress(transferred, totalBytes);
                }
                out.flush();
            } catch (IOException error) {
                writeFailure = error;
            }
            if (!process.waitFor(60, TimeUnit.SECONDS)) {
                throw new IOException("Timed out saving file in guest");
            }
            outDrain.join(2000);
            errDrain.join(2000);
            if (process.exitValue() != 0) {
                throw describeFailure(process.exitValue(), new String(errBuf.toByteArray(), StandardCharsets.UTF_8),
                    "Cannot save file in guest");
            }
            if (writeFailure != null) throw writeFailure;
            String savedPath = parseSavedPath(new String(outBuf.toByteArray(), StandardCharsets.UTF_8));
            notifyMediaScanner(root, savedPath);
            return savedPath;
        } finally {
            if (process.isAlive()) process.destroyForcibly();
        }
    }

    static long pullFile(Context context, File root, int sdk, String guestPath, Uri destUri,
            long totalBytes, Progress progress) throws IOException, InterruptedException {
        String normalized = normalizeGuestDir(guestPath);
        if (ROOT_DIR.equals(normalized)) throw new IOException("Select a file, not /sdcard");
        Process process = DirectImage.admin(root, "/", Arrays.asList("/system/bin/sh", "-c", PULL_SCRIPT, "--", normalized));
        ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
        Thread errDrain = startDrainThread(process.getErrorStream(), errBuf, MAX_ERROR_BYTES);
        long transferred = 0;
        try {
            process.getOutputStream().close();
            try (InputStream in = process.getInputStream();
                 OutputStream out = context.getContentResolver().openOutputStream(destUri)) {
                if (out == null) throw new IOException("Cannot open destination file on host");
                byte[] buffer = new byte[IO_BUFFER_BYTES];
                int n;
                while ((n = in.read(buffer)) != -1) {
                    if (Thread.currentThread().isInterrupted()) throw new InterruptedIOException("Transfer cancelled");
                    transferred += n;
                    if (transferred > MAX_FILE_BYTES) throw new IOException("File exceeds 4 GiB transfer limit");
                    out.write(buffer, 0, n);
                    if (progress != null) progress.onProgress(transferred, totalBytes);
                }
                out.flush();
            }
            if (!process.waitFor(30, TimeUnit.SECONDS)) {
                throw new IOException("Timed out reading file from guest");
            }
            errDrain.join(2000);
            if (process.exitValue() != 0) {
                throw describeFailure(process.exitValue(), new String(errBuf.toByteArray(), StandardCharsets.UTF_8),
                    "Cannot read file from guest");
            }
            return transferred;
        } finally {
            if (process.isAlive()) process.destroyForcibly();
        }
    }

    private static void notifyMediaScanner(File root, String savedPath) {
        Process process = null;
        try {
            String uri = "file://" + encodeFileUriPath(savedPath);
            process = DirectImage.admin(root, "/", Arrays.asList(
                "/system/bin/am", "broadcast", "-a", "android.intent.action.MEDIA_SCANNER_SCAN_FILE", "-d", uri));
            process.getOutputStream().close();
            process.waitFor(5, TimeUnit.SECONDS);
        } catch (Exception ignored) {
            // Best-effort MediaStore notification; file is already written.
        } finally {
            if (process != null && process.isAlive()) process.destroyForcibly();
        }
    }

    private static void ensureHelperJar(Context context, File root) throws IOException {
        synchronized (HELPER_LOCK) {
            File apkFile = new File(context.getApplicationInfo().sourceDir);
            File tmpDir = new File(root, "tmp");
            if (!tmpDir.isDirectory() && !tmpDir.mkdirs()) {
                throw new IOException("Cannot create guest tmp directory");
            }
            File jarFile = new File(tmpDir, "pocket-transfer-tools.jar");
            File stampFile = new File(tmpDir, "pocket-transfer-tools.stamp");
            try (ZipFile apk = new ZipFile(apkFile)) {
                ZipEntry dex = apk.getEntry("classes.dex");
                if (dex == null) throw new IOException("Manager classes.dex is unavailable");
                String expectedStamp = apkFile.length() + ":" + apkFile.lastModified() + ":" + dex.getCrc() + ":" + dex.getSize();
                if (jarFile.isFile() && stampFile.isFile()) {
                    String current = new String(Files.readAllBytes(stampFile.toPath()), StandardCharsets.UTF_8).trim();
                    if (expectedStamp.equals(current)) return;
                }
                File staging = new File(tmpDir, "pocket-transfer-tools.jar.new");
                try (InputStream in = apk.getInputStream(dex);
                     ZipOutputStream zos = new ZipOutputStream(new FileOutputStream(staging))) {
                    ZipEntry outEntry = new ZipEntry("classes.dex");
                    zos.putNextEntry(outEntry);
                    byte[] buffer = new byte[IO_BUFFER_BYTES];
                    int n;
                    while ((n = in.read(buffer)) != -1) zos.write(buffer, 0, n);
                    zos.closeEntry();
                }
                try { Os.chmod(staging.getPath(), 0644); } catch (Exception ignored) { }
                Files.move(staging.toPath(), jarFile.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
                Files.write(stampFile.toPath(), expectedStamp.getBytes(StandardCharsets.UTF_8));
            }
        }
    }

    private static String clipboardCommand(int sdk, String mode) throws IOException {
        String className = GuestClipboardHelper.class.getName();
        if (sdk == 32) {
            return ". /system/etc/pocket-runtime-env.sh; export LD_PRELOAD=/system/lib64/libpocket_binder_api32.so; "
                + "exec /system/bin/pocket-app-process-api32 -Xnorelocate -Xnoimage-dex2oat "
                + "-Ximage:/apex/com.android.art/javalib/boot.art:/system/framework/boot-framework.art "
                + "-cp " + HELPER_GUEST_PATH + " /system/bin " + className + " " + mode;
        }
        if (sdk == 29) {
            return "export CLASSPATH=" + HELPER_GUEST_PATH + "; "
                + "exec /system/bin/pocket-app-process-api29 -Xnorelocate -Xnoimage-dex2oat "
                + "-Ximage:/system/framework/boot.art /system/bin " + className + " " + mode;
        }
        if (sdk == 28) {
            return "export CLASSPATH=" + HELPER_GUEST_PATH + "; "
                + "exec /system/bin/pocket-app-process-api28 /system/bin " + className + " " + mode;
        }
        throw new IOException("Clipboard transfer requires Android 9, 10, or 12L");
    }

    static String getGuestClipboard(Context context, File root, int sdk) throws IOException, InterruptedException {
        ensureHelperJar(context, root);
        String command = clipboardCommand(sdk, "get");
        Process process = DirectImage.admin(root, "/", Arrays.asList("/system/bin/sh", "-c", command));
        ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
        Thread errDrain = startDrainThread(process.getErrorStream(), errBuf, MAX_ERROR_BYTES);
        try {
            process.getOutputStream().close();
            byte[] outBytes = readBounded(process.getInputStream(), MAX_CLIPBOARD_BYTES * 2);
            if (!process.waitFor(20, TimeUnit.SECONDS)) {
                throw new IOException("Timed out reading guest clipboard");
            }
            errDrain.join(2000);
            if (process.exitValue() != 0) {
                throw describeFailure(process.exitValue(), new String(errBuf.toByteArray(), StandardCharsets.UTF_8),
                    "Cannot read guest clipboard");
            }
            return parseClipboardGetOutput(new String(outBytes, StandardCharsets.UTF_8));
        } finally {
            if (process.isAlive()) process.destroyForcibly();
        }
    }

    static int setGuestClipboard(Context context, File root, int sdk, String text) throws IOException, InterruptedException {
        if (text == null || text.isEmpty()) throw new IOException("Host clipboard has no text");
        byte[] utf8 = text.getBytes(StandardCharsets.UTF_8);
        if (utf8.length > MAX_CLIPBOARD_BYTES) {
            throw new IOException("Clipboard text exceeds " + (MAX_CLIPBOARD_BYTES / 1024) + " KiB limit");
        }
        ensureHelperJar(context, root);
        String command = clipboardCommand(sdk, "set");
        Process process = DirectImage.admin(root, "/", Arrays.asList("/system/bin/sh", "-c", command));
        ByteArrayOutputStream outBuf = new ByteArrayOutputStream();
        ByteArrayOutputStream errBuf = new ByteArrayOutputStream();
        Thread outDrain = startDrainThread(process.getInputStream(), outBuf, MAX_ERROR_BYTES);
        Thread errDrain = startDrainThread(process.getErrorStream(), errBuf, MAX_ERROR_BYTES);
        try {
            try (OutputStream out = process.getOutputStream()) {
                out.write(utf8);
                out.flush();
            } catch (IOException ignored) { }
            if (!process.waitFor(20, TimeUnit.SECONDS)) {
                throw new IOException("Timed out writing guest clipboard");
            }
            outDrain.join(2000);
            errDrain.join(2000);
            if (process.exitValue() != 0) {
                throw describeFailure(process.exitValue(), new String(errBuf.toByteArray(), StandardCharsets.UTF_8),
                    "Cannot write guest clipboard");
            }
            String stdout = new String(outBuf.toByteArray(), StandardCharsets.UTF_8);
            for (String line : stdout.split("\n")) {
                if (line.trim().startsWith(GuestClipboardHelper.PREFIX_OK)) return utf8.length;
            }
            throw new IOException("Guest clipboard did not confirm update");
        } finally {
            if (process.isAlive()) process.destroyForcibly();
        }
    }
}
