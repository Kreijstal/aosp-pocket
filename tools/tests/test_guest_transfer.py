# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for GuestTransfer path/filename/listing/clipboard helpers and manifest wiring."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[2]
ANDROID_JAR = ROOT.parent / 'helloworldandroid/vendor/android-platforms/android-36/android.jar'

TEST_HARNESS = r'''
package dev.kreijstal.aosppocket.runtime;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Base64;
import java.util.List;

public final class GuestTransferSelfTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }
    private static void checkThrows(Runnable r, String msg) {
        try { r.run(); }
        catch (Throwable ok) { return; }
        throw new AssertionError("Expected failure: " + msg);
    }
    private static void checkDirThrows(String path) {
        try {
            GuestTransfer.normalizeGuestDir(path);
            throw new AssertionError("Expected normalizeGuestDir to reject: " + path);
        } catch (IOException expected) { }
    }
    private static void checkJoinThrows(String dir, String name) {
        try {
            GuestTransfer.joinGuestPath(dir, name);
            throw new AssertionError("Expected joinGuestPath to reject: " + dir + " + " + name);
        } catch (IOException expected) { }
    }
    public static void main(String[] args) throws Exception {
        // normalizeGuestDir
        check("/sdcard/Download".equals(GuestTransfer.normalizeGuestDir(null)), "null default");
        check("/sdcard/Download".equals(GuestTransfer.normalizeGuestDir("")), "empty default");
        check("/sdcard".equals(GuestTransfer.normalizeGuestDir("/sdcard/")), "root trailing slash");
        check("/sdcard/Download/sub".equals(GuestTransfer.normalizeGuestDir("/sdcard//Download///sub/")), "collapse slashes");
        checkDirThrows("/data/local/tmp");
        checkDirThrows("/sdcard/../data");
        checkDirThrows("/sdcard/./Download");
        checkDirThrows("/sdcard2");
        checkDirThrows("/sdcard/bad\0name");
        checkDirThrows("/sdcard/bad\nname");

        // parentGuestDir
        check(GuestTransfer.parentGuestDir("/sdcard") == null, "root parent is null");
        check("/sdcard".equals(GuestTransfer.parentGuestDir("/sdcard/Download")), "download parent");
        check("/sdcard/Download".equals(GuestTransfer.parentGuestDir("/sdcard/Download/nested")), "nested parent");

        // joinGuestPath
        check("/sdcard/Download/report.pdf".equals(GuestTransfer.joinGuestPath("/sdcard/Download", "report.pdf")), "join normal");
        checkJoinThrows("/sdcard/Download", "..");
        checkJoinThrows("/sdcard/Download", ".");
        checkJoinThrows("/sdcard/Download", "a/b");
        checkJoinThrows("/sdcard/Download", "a\\b");
        checkJoinThrows("/sdcard/Download", "a\0b");

        // sanitizeFileName
        check("photo.jpg".equals(GuestTransfer.sanitizeFileName("/storage/emulated/0/DCIM/photo.jpg")), "strip unix path");
        check("doc.txt".equals(GuestTransfer.sanitizeFileName("C:\\Users\\test\\doc.txt")), "strip windows path");
        check("a_b_c.txt".equals(GuestTransfer.sanitizeFileName("a:b*c.txt")), "replace illegal chars");
        check("secret.txt".equals(GuestTransfer.sanitizeFileName("...secret.txt...")), "trim leading/trailing dots");
        check("transferred-file".equals(GuestTransfer.sanitizeFileName("...")), "empty fallback");
        check("transferred-file".equals(GuestTransfer.sanitizeFileName(null)), "null fallback");
        check("ab.txt".equals(GuestTransfer.sanitizeFileName("a\u0000\nb.txt")), "strip control chars");
        StringBuilder longName = new StringBuilder();
        for (int i = 0; i < 240; i++) longName.append('x');
        longName.append(".tar.gz");
        String sanitizedLong = GuestTransfer.sanitizeFileName(longName.toString());
        check(sanitizedLong.length() <= 180 && sanitizedLong.endsWith(".gz"), "truncate long filename keeping ext: " + sanitizedLong);

        // splitStemAndExtension
        String[] s1 = GuestTransfer.splitStemAndExtension("report.pdf");
        check("report".equals(s1[0]) && ".pdf".equals(s1[1]), "split normal");
        String[] s2 = GuestTransfer.splitStemAndExtension("archive.tar.gz");
        check("archive.tar".equals(s2[0]) && ".gz".equals(s2[1]), "split multi-dot");
        String[] s3 = GuestTransfer.splitStemAndExtension("README");
        check("README".equals(s3[0]) && "".equals(s3[1]), "split no ext");

        // parseListing (NUL-delimited, dirs first, case-insensitive, special chars)
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        String[] recs = {
            "f", "1024", "1700000001", "zeta.txt",
            "d", "0", "1700000002", "Photos",
            "f", "55", "1700000003", "Alpha | pipe\nline.txt",
            "d", "0", "1700000004", "archive",
            "f", "10", "1700000005", "../escape",
            "x", "10", "1700000006", "unknown-kind"
        };
        for (String field : recs) {
            raw.write(field.getBytes(StandardCharsets.UTF_8));
            raw.write(0);
        }
        List<GuestTransfer.Entry> entries = GuestTransfer.parseListing(raw.toByteArray(), "/sdcard/Download");
        check(entries.size() == 4, "expected 4 valid entries, got " + entries.size());
        check(entries.get(0).directory && "archive".equals(entries.get(0).name), "dir 0");
        check(entries.get(1).directory && "Photos".equals(entries.get(1).name), "dir 1");
        check(!entries.get(2).directory && "Alpha | pipe\nline.txt".equals(entries.get(2).name) && entries.get(2).size == 55, "file 0");
        check(!entries.get(3).directory && "zeta.txt".equals(entries.get(3).name) && "/sdcard/Download/zeta.txt".equals(entries.get(3).path), "file 1");

        // parseSavedPath
        check("/sdcard/Download/test (1).pdf".equals(
            GuestTransfer.parseSavedPath("noise\nPOCKET_XFER_SAVED\t/sdcard/Download/test (1).pdf\n")), "parse saved path");
        checkThrows(() -> {
            try { GuestTransfer.parseSavedPath("POCKET_XFER_SAVED\t/data/local/tmp/x\n"); }
            catch (IOException e) { throw new RuntimeException(e); }
        }, "reject saved path outside /sdcard");

        // parseClipboardGetOutput
        check(GuestTransfer.parseClipboardGetOutput("WARNING: something\nPOCKET_CLIPBOARD_EMPTY\n") == null, "empty clipboard");
        checkThrows(() -> {
            try { GuestTransfer.parseClipboardGetOutput("POCKET_CLIPBOARD_LOCKED\n"); }
            catch (IOException e) { throw new RuntimeException(e); }
        }, "locked clipboard throws clear error");
        String sample = "Hello 🌍\nLine 2 & <xml> \"quotes\"";
        String b64 = Base64.getEncoder().encodeToString(sample.getBytes(StandardCharsets.UTF_8));
        check(sample.equals(GuestTransfer.parseClipboardGetOutput("art info\nPOCKET_CLIPBOARD_B64 " + b64 + "\n")), "utf8 clipboard roundtrip");
        checkThrows(() -> {
            try { GuestTransfer.parseClipboardGetOutput("POCKET_CLIPBOARD_B64 !!!not-base64!!!"); }
            catch (IOException e) { throw new RuntimeException(e); }
        }, "reject bad base64");

        // encodeFileUriPath
        check("/sdcard/Download/hello%20world%20%231.txt".equals(
            GuestTransfer.encodeFileUriPath("/sdcard/Download/hello world #1.txt")), "encode file uri");

        // formatSize
        check("0 B".equals(GuestTransfer.formatSize(0)), "0 B");
        check("512 B".equals(GuestTransfer.formatSize(512)), "512 B");
        check("2.0 KB".equals(GuestTransfer.formatSize(2048)), "2.0 KB");
        check("1.5 MB".equals(GuestTransfer.formatSize(1572864)), "1.5 MB");

        System.out.println("GUEST_TRANSFER_SELF_TEST_PASS");
    }
}
'''


def _find_jdk():
    for candidate in ('/usr/lib/jvm/java-17-openjdk/bin', '/usr/lib/jvm/default/bin'):
        javac = Path(candidate) / 'javac'
        java = Path(candidate) / 'java'
        if javac.is_file() and java.is_file():
            return str(javac), str(java)
    return 'javac', 'java'


class GuestTransferTest(unittest.TestCase):
    def test_manifest_registers_transfer_activity_without_storage_permissions(self):
        tree = ET.parse(ROOT / 'runtime/app/AndroidManifest.xml')
        ns = '{http://schemas.android.com/apk/res/android}'
        manifest = tree.getroot()
        perms = [elem.get(ns + 'name', '') for elem in manifest.findall('uses-permission')]
        for forbidden in (
            'android.permission.READ_EXTERNAL_STORAGE',
            'android.permission.WRITE_EXTERNAL_STORAGE',
            'android.permission.MANAGE_EXTERNAL_STORAGE',
        ):
            self.assertNotIn(forbidden, perms)
        app = manifest.find('application')
        activities = {elem.get(ns + 'name'): elem for elem in app.findall('activity')}
        self.assertIn('.TransferActivity', activities)
        self.assertEqual(activities['.TransferActivity'].get(ns + 'exported'), 'false')

    @unittest.skipUnless(ANDROID_JAR.is_file(), 'Local android.jar not present')
    def test_java_helpers(self):
        javac, java = _find_jdk()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            harness = tmp_path / 'GuestTransferSelfTest.java'
            harness.write_text(TEST_HARNESS, encoding='utf-8')
            classes = tmp_path / 'classes'
            classes.mkdir()
            runtime_dir = ROOT / 'runtime/app/src/dev/kreijstal/aosppocket/runtime'
            # Compile GuestTransfer + GuestClipboardHelper + DirectImage/SyscallBackend stubs?
            # Just compile all runtime sources so DirectImage/GuestTransfer resolve cleanly.
            sources = sorted((ROOT / 'runtime/app/src').rglob('*.java'))
            sources += sorted((ROOT / 'runtime/storage/src').rglob('*.java'))
            sources.append(ROOT / 'runtime/direct/BootBattery.java')
            sources.append(harness)
            subprocess.run(
                [javac, '--release', '8', '-cp', str(ANDROID_JAR), '-d', str(classes), *map(str, sources)],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            result = subprocess.run(
                [java, '-cp', str(classes) + os.pathsep + str(ANDROID_JAR),
                 'dev.kreijstal.aosppocket.runtime.GuestTransferSelfTest'],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('GUEST_TRANSFER_SELF_TEST_PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
