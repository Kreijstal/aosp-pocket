// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.app.ActivityManager;
import android.content.*;
import android.graphics.Color;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.view.*;
import android.webkit.MimeTypeMap;
import android.widget.*;
import java.io.IOException;
import java.util.*;

/** Explicit owner-initiated file and clipboard transfer UI between host and guest. */
public final class TransferActivity extends RuntimeActivity {
    private static final int REQUEST_SEND_FILE = 101;
    private static final int REQUEST_SAVE_FILE = 102;

    private Button sendClipboard, receiveClipboard, sendFile, refreshFiles, upDir, downloadDir;
    private TextView clipboardStatus, pathView, transferStatus, emptyView;
    private ListView fileList;
    private FileAdapter adapter;

    private String currentDir = GuestTransfer.DEFAULT_DIR;
    private boolean listing, transferring, clipboardBusy, loadedOnce;
    private final ArrayDeque<Uri> pendingUploads = new ArrayDeque<>();
    private String pendingPullPath, pendingPullName;
    private long pendingPullSize = -1;
    private Uri pendingPullDest;

    static String readHostClipboardText(Context context) {
        ClipboardManager cm = (ClipboardManager) context.getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm == null) return null;
        ClipData clip = cm.getPrimaryClip();
        if (clip == null || clip.getItemCount() == 0) return null;
        CharSequence text = clip.getItemAt(0).coerceToText(context);
        return text == null ? null : text.toString();
    }

    static boolean writeHostClipboardText(Context context, String text) {
        ClipboardManager cm = (ClipboardManager) context.getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm == null) return false;
        cm.setPrimaryClip(ClipData.newPlainText("Pocket guest clipboard", text));
        return true;
    }

    @Override public void onCreate(Bundle state) {
        setTheme(android.R.style.Theme_Material_Light_NoActionBar);
        super.onCreate(state);
        if (state != null) {
            currentDir = state.getString("current_dir", GuestTransfer.DEFAULT_DIR);
            pendingPullPath = state.getString("pending_pull_path", null);
            pendingPullName = state.getString("pending_pull_name", null);
            pendingPullSize = state.getLong("pending_pull_size", -1);
        }
        setTaskDescription(new ActivityManager.TaskDescription("Pocket Manager", null, 0xff24465e));

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(12), dp(8), dp(12), dp(8));

        LinearLayout topBar = new LinearLayout(this);
        topBar.setGravity(Gravity.CENTER_VERTICAL);
        Button back = new Button(this);
        back.setText("Back");
        back.setOnClickListener(v -> finish());
        topBar.addView(back, new LinearLayout.LayoutParams(-2, dp(42)));
        TextView heading = new TextView(this);
        heading.setText("Files & clipboard");
        heading.setTextSize(20);
        heading.setTypeface(null, Typeface.BOLD);
        heading.setPadding(dp(10), 0, 0, 0);
        topBar.addView(heading, new LinearLayout.LayoutParams(0, -2, 1));
        root.addView(topBar, new LinearLayout.LayoutParams(-1, -2));

        status = new TextView(this);
        status.setTextColor(Color.DKGRAY);
        status.setPadding(0, dp(2), 0, dp(6));
        root.addView(status, new LinearLayout.LayoutParams(-1, -2));

        // Clipboard section
        LinearLayout clipBox = new LinearLayout(this);
        clipBox.setOrientation(LinearLayout.VERTICAL);
        clipBox.setBackgroundColor(0xffeef1f4);
        clipBox.setPadding(dp(10), dp(8), dp(10), dp(8));

        TextView clipHeading = new TextView(this);
        clipHeading.setText("Clipboard");
        clipHeading.setTextSize(16);
        clipHeading.setTypeface(null, Typeface.BOLD);
        clipBox.addView(clipHeading);

        LinearLayout clipButtons = new LinearLayout(this);
        sendClipboard = button("Host → Guest", clipButtons, v -> sendHostClipboard());
        receiveClipboard = button("Guest → Host", clipButtons, v -> copyGuestClipboard());
        clipBox.addView(clipButtons, new LinearLayout.LayoutParams(-1, dp(44)));

        CheckBox autoSyncCheck = new CheckBox(this);
        autoSyncCheck.setText("Auto-sync clipboard when switching apps");
        autoSyncCheck.setChecked(GuestService.isAutoClipboardSyncEnabled(this));
        autoSyncCheck.setOnCheckedChangeListener((btn, checked) -> {
            GuestService.setAutoClipboardSyncEnabled(this, checked);
            clipboardStatus.setText(checked
                ? "Auto-syncs Host ↔ Guest when switching into/out of Pocket."
                : "Manual one-tap transfer only.");
        });
        clipBox.addView(autoSyncCheck, new LinearLayout.LayoutParams(-1, -2));

        clipboardStatus = new TextView(this);
        clipboardStatus.setText(autoSyncCheck.isChecked()
            ? "Auto-syncs Host ↔ Guest when switching into/out of Pocket."
            : "Manual one-tap transfer only.");
        clipboardStatus.setTextColor(Color.DKGRAY);
        clipboardStatus.setTextSize(12);
        clipboardStatus.setPadding(0, dp(4), 0, 0);
        clipBox.addView(clipboardStatus);

        LinearLayout.LayoutParams clipLp = new LinearLayout.LayoutParams(-1, -2);
        clipLp.bottomMargin = dp(10);
        root.addView(clipBox, clipLp);

        // Files section
        TextView filesHeading = new TextView(this);
        filesHeading.setText("Guest files");
        filesHeading.setTextSize(16);
        filesHeading.setTypeface(null, Typeface.BOLD);
        root.addView(filesHeading);

        LinearLayout fileActions = new LinearLayout(this);
        sendFile = button("Send file to guest", fileActions, v -> pickFilesToSend());
        refreshFiles = button("Refresh", fileActions, v -> loadDirectory(currentDir));
        root.addView(fileActions, new LinearLayout.LayoutParams(-1, dp(44)));

        LinearLayout pathBar = new LinearLayout(this);
        pathBar.setGravity(Gravity.CENTER_VERTICAL);
        pathBar.setPadding(0, dp(4), 0, dp(4));
        upDir = new Button(this);
        upDir.setText("Up");
        upDir.setOnClickListener(v -> navigateUp());
        pathBar.addView(upDir, new LinearLayout.LayoutParams(-2, dp(38)));

        pathView = new TextView(this);
        pathView.setText(currentDir);
        pathView.setTypeface(Typeface.MONOSPACE);
        pathView.setTextSize(13);
        pathView.setPadding(dp(8), 0, dp(8), 0);
        pathBar.addView(pathView, new LinearLayout.LayoutParams(0, -2, 1));

        downloadDir = new Button(this);
        downloadDir.setText("Download");
        downloadDir.setOnClickListener(v -> loadDirectory(GuestTransfer.DEFAULT_DIR));
        pathBar.addView(downloadDir, new LinearLayout.LayoutParams(-2, dp(38)));
        root.addView(pathBar, new LinearLayout.LayoutParams(-1, -2));

        transferStatus = new TextView(this);
        transferStatus.setText("Tap a folder to browse, or tap a file to save a copy to this device.");
        transferStatus.setTextColor(Color.DKGRAY);
        transferStatus.setTextSize(12);
        transferStatus.setPadding(0, 0, 0, dp(6));
        root.addView(transferStatus, new LinearLayout.LayoutParams(-1, -2));

        FrameLayout listHost = new FrameLayout(this);
        fileList = new ListView(this);
        adapter = new FileAdapter();
        fileList.setAdapter(adapter);
        fileList.setOnItemClickListener((parent, view, position, id) -> {
            GuestTransfer.Entry entry = adapter.getItem(position);
            if (entry == null || transferring || listing) return;
            if (entry.directory) {
                loadDirectory(entry.path);
            } else {
                pickSaveDestination(entry);
            }
        });
        listHost.addView(fileList, new FrameLayout.LayoutParams(-1, -1));

        emptyView = new TextView(this);
        emptyView.setGravity(Gravity.CENTER);
        emptyView.setTextColor(Color.DKGRAY);
        emptyView.setPadding(dp(16), dp(24), dp(16), dp(24));
        emptyView.setText("Connecting to Android…");
        listHost.addView(emptyView, new FrameLayout.LayoutParams(-1, -1));
        fileList.setEmptyView(emptyView);

        root.addView(listHost, new LinearLayout.LayoutParams(-1, 0, 1));

        setContentView(root);
        updateControls();
    }

    @Override protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putString("current_dir", currentDir);
        out.putString("pending_pull_path", pendingPullPath);
        out.putString("pending_pull_name", pendingPullName);
        out.putLong("pending_pull_size", pendingPullSize);
    }

    @Override public void onGuestChanged() {
        super.onGuestChanged();
        if (sendClipboard == null) return;
        updateControls();
        if (runtime != null && runtime.canTransfer()) {
            if (!loadedOnce && !listing) {
                loadedOnce = true;
                loadDirectory(currentDir);
            }
            drainPendingTransfers();
        } else if (runtime != null) {
            loadedOnce = false;
            adapter.clear();
            String reason = runtime.transferUnavailableReason();
            emptyView.setText(reason == null ? "Guest is unavailable." : reason);
        }
    }

    private void updateControls() {
        boolean active = runtime != null && runtime.canTransfer();
        sendClipboard.setEnabled(active && !clipboardBusy);
        receiveClipboard.setEnabled(active && !clipboardBusy);
        sendFile.setEnabled(active && !transferring);
        refreshFiles.setEnabled(active && !listing && !transferring);
        boolean canGoUp = false;
        try { canGoUp = GuestTransfer.parentGuestDir(currentDir) != null; } catch (IOException ignored) { }
        upDir.setEnabled(active && canGoUp && !listing && !transferring);
        downloadDir.setEnabled(active && !GuestTransfer.DEFAULT_DIR.equals(currentDir) && !listing && !transferring);
        pathView.setText(currentDir);
    }

    private void sendHostClipboard() {
        if (runtime == null || !runtime.canTransfer() || clipboardBusy) return;
        String text = readHostClipboardText(this);
        if (text == null || text.isEmpty()) {
            clipboardStatus.setText("Host clipboard is empty.");
            Toast.makeText(this, "Host clipboard is empty", Toast.LENGTH_SHORT).show();
            return;
        }
        clipboardBusy = true;
        clipboardStatus.setText("Sending clipboard to Android " + runtime.androidVersion() + "…");
        updateControls();
        final int chars = text.length();
        final String guestName = "Android " + runtime.androidVersion();
        runtime.writeGuestClipboard(text, (bytes, error) -> {
            if (isDestroyed()) return;
            clipboardBusy = false;
            updateControls();
            if (error != null) {
                clipboardStatus.setText("Clipboard send failed: " + error);
                Toast.makeText(this, "Clipboard send failed: " + error, Toast.LENGTH_LONG).show();
            } else {
                String msg = "Sent " + chars + " character" + (chars == 1 ? "" : "s") + " to " + guestName + " clipboard.";
                clipboardStatus.setText(msg);
                Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
            }
        });
    }

    private void copyGuestClipboard() {
        if (runtime == null || !runtime.canTransfer() || clipboardBusy) return;
        clipboardBusy = true;
        final String guestName = "Android " + runtime.androidVersion();
        clipboardStatus.setText("Reading " + guestName + " clipboard…");
        updateControls();
        runtime.readGuestClipboard((text, error) -> {
            if (isDestroyed()) return;
            clipboardBusy = false;
            updateControls();
            if (error != null) {
                clipboardStatus.setText("Clipboard read failed: " + error);
                Toast.makeText(this, "Clipboard read failed: " + error, Toast.LENGTH_LONG).show();
            } else if (text == null || text.isEmpty()) {
                clipboardStatus.setText(guestName + " clipboard is empty.");
                Toast.makeText(this, guestName + " clipboard is empty", Toast.LENGTH_SHORT).show();
            } else {
                writeHostClipboardText(this, text);
                int chars = text.length();
                String msg = "Copied " + chars + " character" + (chars == 1 ? "" : "s") + " from " + guestName + ".";
                clipboardStatus.setText(msg);
                Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
            }
        });
    }

    private void navigateUp() {
        try {
            String parent = GuestTransfer.parentGuestDir(currentDir);
            if (parent != null) loadDirectory(parent);
        } catch (IOException ignored) { }
    }

    private void loadDirectory(String dir) {
        if (runtime == null || !runtime.canTransfer() || listing) return;
        final String target;
        try { target = GuestTransfer.normalizeGuestDir(dir); }
        catch (IOException bad) {
            Toast.makeText(this, bad.getMessage(), Toast.LENGTH_LONG).show();
            return;
        }
        listing = true;
        currentDir = target;
        emptyView.setText("Loading " + target + "…");
        updateControls();
        runtime.listGuestFiles(target, (entries, error) -> {
            if (isDestroyed()) return;
            listing = false;
            updateControls();
            if (error != null) {
                adapter.clear();
                emptyView.setText(error);
                transferStatus.setText("Cannot list " + target + ": " + error);
            } else {
                adapter.setEntries(entries == null ? Collections.emptyList() : entries);
                if (adapter.isEmpty()) {
                    emptyView.setText("No files in " + target + ".");
                }
                if (!transferring) {
                    int count = adapter.getCount();
                    transferStatus.setText(count + " item" + (count == 1 ? "" : "s") + " in " + target
                        + " · tap a file to save to host");
                }
            }
        });
    }

    private void pickFilesToSend() {
        if (runtime == null || !runtime.canTransfer() || transferring) return;
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType("*/*")
            .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        startActivityForResult(intent, REQUEST_SEND_FILE);
    }

    private void pickSaveDestination(GuestTransfer.Entry entry) {
        if (runtime == null || !runtime.canTransfer() || transferring) return;
        pendingPullPath = entry.path;
        pendingPullName = entry.name;
        pendingPullSize = entry.size;
        String mime = guessMimeType(entry.name);
        Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType(mime)
            .putExtra(Intent.EXTRA_TITLE, entry.name);
        startActivityForResult(intent, REQUEST_SAVE_FILE);
    }

    private static String guessMimeType(String fileName) {
        int dot = fileName.lastIndexOf('.');
        if (dot > 0 && dot < fileName.length() - 1) {
            String ext = fileName.substring(dot + 1).toLowerCase(Locale.ROOT);
            String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            if (mime != null && !mime.isEmpty()) return mime;
        }
        return "application/octet-stream";
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null) {
            if (request == REQUEST_SAVE_FILE) {
                pendingPullPath = null;
                pendingPullName = null;
                pendingPullSize = -1;
            }
            return;
        }
        if (request == REQUEST_SEND_FILE) {
            ClipData clip = data.getClipData();
            if (clip != null && clip.getItemCount() > 0) {
                for (int i = 0; i < clip.getItemCount(); i++) {
                    Uri uri = clip.getItemAt(i).getUri();
                    if (uri != null) pendingUploads.add(uri);
                }
            } else if (data.getData() != null) {
                pendingUploads.add(data.getData());
            }
            drainPendingTransfers();
        } else if (request == REQUEST_SAVE_FILE && data.getData() != null && pendingPullPath != null) {
            pendingPullDest = data.getData();
            drainPendingTransfers();
        }
    }

    private void drainPendingTransfers() {
        if (runtime == null || !runtime.canTransfer() || transferring) return;
        if (pendingPullDest != null && pendingPullPath != null) {
            final String path = pendingPullPath;
            final String name = pendingPullName != null ? pendingPullName : "file";
            final long total = pendingPullSize;
            final Uri dest = pendingPullDest;
            pendingPullPath = null;
            pendingPullName = null;
            pendingPullSize = -1;
            pendingPullDest = null;
            startPull(path, name, total, dest);
            return;
        }
        if (!pendingUploads.isEmpty()) {
            Uri next = pendingUploads.poll();
            if (next != null) startUpload(next);
        }
    }

    private void startUpload(Uri sourceUri) {
        transferring = true;
        final String displayName = GuestTransfer.resolveDisplayName(this, sourceUri);
        final long totalBytes = GuestTransfer.resolveSize(this, sourceUri);
        final String destDir = currentDir;
        transferStatus.setText("Sending " + displayName + " to " + destDir + "…");
        updateControls();
        runtime.sendFileToGuest(sourceUri, destDir, displayName, totalBytes,
            (done, total) -> {
                if (isDestroyed()) return;
                String detail = total > 0
                    ? GuestTransfer.formatSize(done) + " / " + GuestTransfer.formatSize(total)
                    : GuestTransfer.formatSize(done);
                transferStatus.setText("Sending " + displayName + " (" + detail + ")…");
            },
            (savedPath, error) -> {
                if (isDestroyed()) return;
                transferring = false;
                updateControls();
                if (error != null) {
                    pendingUploads.clear();
                    transferStatus.setText("Send failed: " + error);
                    Toast.makeText(this, "Send failed: " + error, Toast.LENGTH_LONG).show();
                } else {
                    String msg = "Saved to guest: " + savedPath;
                    transferStatus.setText(msg);
                    Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
                    if (!pendingUploads.isEmpty()) {
                        drainPendingTransfers();
                    } else {
                        loadDirectory(currentDir);
                    }
                }
            });
    }

    private void startPull(String guestPath, String name, long totalBytes, Uri destUri) {
        transferring = true;
        transferStatus.setText("Saving " + name + " to host…");
        updateControls();
        runtime.pullFileFromGuest(guestPath, destUri, totalBytes,
            (done, total) -> {
                if (isDestroyed()) return;
                String detail = total > 0
                    ? GuestTransfer.formatSize(done) + " / " + GuestTransfer.formatSize(total)
                    : GuestTransfer.formatSize(done);
                transferStatus.setText("Saving " + name + " (" + detail + ")…");
            },
            (bytes, error) -> {
                if (isDestroyed()) return;
                transferring = false;
                updateControls();
                if (error != null) {
                    transferStatus.setText("Save failed: " + error);
                    Toast.makeText(this, "Save failed: " + error, Toast.LENGTH_LONG).show();
                } else {
                    String msg = "Saved " + name + " (" + GuestTransfer.formatSize(bytes == null ? 0 : bytes) + ") to host.";
                    transferStatus.setText(msg);
                    Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
                    drainPendingTransfers();
                }
            });
    }

    private final class FileAdapter extends BaseAdapter {
        private final List<GuestTransfer.Entry> items = new ArrayList<>();

        void setEntries(List<GuestTransfer.Entry> next) {
            items.clear();
            items.addAll(next);
            notifyDataSetChanged();
        }

        void clear() {
            items.clear();
            notifyDataSetChanged();
        }

        @Override public int getCount() { return items.size(); }
        @Override public GuestTransfer.Entry getItem(int position) { return items.get(position); }
        @Override public long getItemId(int position) { return position; }

        @Override public View getView(int position, View convertView, ViewGroup parent) {
            LinearLayout row;
            TextView title;
            TextView subtitle;
            if (convertView instanceof LinearLayout && convertView.getTag() instanceof TextView[]) {
                row = (LinearLayout) convertView;
                TextView[] views = (TextView[]) row.getTag();
                title = views[0];
                subtitle = views[1];
            } else {
                row = new LinearLayout(TransferActivity.this);
                row.setOrientation(LinearLayout.VERTICAL);
                row.setPadding(dp(8), dp(10), dp(8), dp(10));
                title = new TextView(TransferActivity.this);
                title.setTextSize(15);
                subtitle = new TextView(TransferActivity.this);
                subtitle.setTextSize(12);
                row.addView(title);
                row.addView(subtitle);
                row.setTag(new TextView[]{title, subtitle});
            }
            GuestTransfer.Entry entry = items.get(position);
            if (entry.directory) {
                title.setText(entry.name + "/");
                title.setTextColor(0xff16746e);
                title.setTypeface(null, Typeface.BOLD);
                subtitle.setText("Folder");
                subtitle.setTextColor(Color.DKGRAY);
            } else {
                title.setText(entry.name);
                title.setTextColor(Color.BLACK);
                title.setTypeface(null, Typeface.NORMAL);
                subtitle.setText(GuestTransfer.formatSize(entry.size) + " · tap to save to host");
                subtitle.setTextColor(Color.DKGRAY);
            }
            return row;
        }
    }
}
