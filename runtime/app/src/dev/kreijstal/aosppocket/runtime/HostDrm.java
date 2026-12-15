// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.media.DeniedByServerException;
import android.media.MediaDrm;
import android.media.MediaDrmException;
import android.media.NotProvisionedException;
import android.media.ResourceBusyException;
import android.media.UnsupportedSchemeException;
import android.os.Build;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.UUID;

/**
 * Host Android MediaDrm passthrough for the guest android.hardware.drm@1.0 HAL.
 * Uses only public Android SDK MediaDrm APIs and bounds/reclaims open plugin handles.
 */
final class HostDrm implements AutoCloseable {
    private static final UUID WIDEVINE_UUID = new UUID(0xedef8ba979d64aceL, 0xa3c827dcd51d21edL);
    private static final UUID CLEARKEY_UUID = new UUID(0xe2719d58a985b3c9L, 0x781ab030af78d30eL);

    // Binary sub-opcodes shared with runtime/api32/drm_hal.cpp.
    private static final int OP_IS_SCHEME_SUPPORTED = 1;
    private static final int OP_IS_MIME_SUPPORTED = 2;
    private static final int OP_CREATE_PLUGIN = 3;
    private static final int OP_DESTROY_PLUGIN = 4;
    private static final int OP_GET_PROP_STRING = 5;
    private static final int OP_GET_PROP_BYTES = 6;
    private static final int OP_SET_PROP_STRING = 7;
    private static final int OP_SET_PROP_BYTES = 8;
    private static final int OP_OPEN_SESSION = 9;
    private static final int OP_CLOSE_SESSION = 10;
    private static final int OP_GET_KEY_REQUEST = 11;
    private static final int OP_PROVIDE_KEY_RESPONSE = 12;
    private static final int OP_REMOVE_KEYS = 13;
    private static final int OP_RESTORE_KEYS = 14;
    private static final int OP_QUERY_KEY_STATUS = 15;
    private static final int OP_GET_PROVISION_REQUEST = 16;
    private static final int OP_PROVIDE_PROVISION_RESPONSE = 17;
    private static final int OP_GET_SECURE_STOPS = 18;
    private static final int OP_GET_SECURE_STOP = 19;
    private static final int OP_RELEASE_ALL_SECURE_STOPS = 20;
    private static final int OP_RELEASE_SECURE_STOP = 21;
    private static final int OP_CRYPTO_OP = 22;

    // HIDL android.hardware.drm@1.0::Status values.
    private static final int STATUS_OK = 0;
    private static final int STATUS_SESSION_NOT_OPENED = 3;
    private static final int STATUS_CANNOT_HANDLE = 4;
    private static final int STATUS_INVALID_STATE = 5;
    private static final int STATUS_BAD_VALUE = 6;
    private static final int STATUS_NOT_PROVISIONED = 7;
    private static final int STATUS_RESOURCE_BUSY = 8;
    private static final int STATUS_DEVICE_REVOKED = 10;
    private static final int STATUS_UNKNOWN = 12;

    private static final int MAX_PLUGINS = 32;
    private static final long IDLE_EXPIRE_MS = 5 * 60 * 1000L;
    private static final int MAX_FIELD_BYTES = 2 * 1024 * 1024;

    private static final class PluginEntry {
        final int id;
        final MediaDrm drm;
        long lastUsedMs;

        PluginEntry(int id, MediaDrm drm, long now) {
            this.id = id;
            this.drm = drm;
            this.lastUsedMs = now;
        }
    }

    private final Map<Integer, PluginEntry> plugins = new HashMap<>();
    private int nextPluginId = 1;

    private static void closeDrm(MediaDrm drm) {
        if (drm == null) return;
        try {
            if (Build.VERSION.SDK_INT >= 28) drm.close();
            else drm.release();
        } catch (Throwable ignored) { }
    }

    private static UUID readUuid(DataInputStream in) throws IOException {
        long msb = in.readLong();
        long lsb = in.readLong();
        return new UUID(msb, lsb);
    }

    private static byte[] readBytes(DataInputStream in) throws IOException {
        int len = in.readInt();
        if (len < 0 || len > MAX_FIELD_BYTES) throw new IOException("Invalid DRM byte length");
        byte[] buf = new byte[len];
        in.readFully(buf);
        return buf;
    }

    private static String readUtf8(DataInputStream in) throws IOException {
        return new String(readBytes(in), StandardCharsets.UTF_8);
    }

    private static void writeBytes(DataOutputStream out, byte[] value) throws IOException {
        if (value == null) {
            out.writeInt(0);
        } else {
            out.writeInt(value.length);
            out.write(value);
        }
    }

    private static void writeUtf8(DataOutputStream out, String value) throws IOException {
        writeBytes(out, value == null ? null : value.getBytes(StandardCharsets.UTF_8));
    }

    private static int mapError(Throwable t) {
        if (t instanceof NotProvisionedException) return STATUS_NOT_PROVISIONED;
        if (t instanceof ResourceBusyException) return STATUS_RESOURCE_BUSY;
        if (t instanceof DeniedByServerException) return STATUS_DEVICE_REVOKED;
        if (t instanceof UnsupportedSchemeException) return STATUS_CANNOT_HANDLE;
        if (t instanceof IllegalArgumentException) return STATUS_BAD_VALUE;
        if (t instanceof UnsupportedOperationException) return STATUS_CANNOT_HANDLE;
        if (t instanceof MediaDrm.MediaDrmStateException || t instanceof IllegalStateException) {
            return STATUS_INVALID_STATE;
        }
        if (t instanceof MediaDrmException) return STATUS_UNKNOWN;
        return STATUS_UNKNOWN;
    }

    private void pruneIdleLocked(long now) {
        Iterator<Map.Entry<Integer, PluginEntry>> it = plugins.entrySet().iterator();
        while (it.hasNext()) {
            PluginEntry entry = it.next().getValue();
            if (now - entry.lastUsedMs > IDLE_EXPIRE_MS) {
                closeDrm(entry.drm);
                it.remove();
            }
        }
        while (plugins.size() >= MAX_PLUGINS) {
            PluginEntry oldest = null;
            for (PluginEntry e : plugins.values()) {
                if (oldest == null || e.lastUsedMs < oldest.lastUsedMs) oldest = e;
            }
            if (oldest == null) break;
            closeDrm(oldest.drm);
            plugins.remove(oldest.id);
        }
    }

    private synchronized PluginEntry getPlugin(int id) {
        PluginEntry entry = plugins.get(id);
        if (entry != null) entry.lastUsedMs = System.currentTimeMillis();
        return entry;
    }

    byte[] handle(byte[] request) throws IOException {
        DataInputStream in = new DataInputStream(new ByteArrayInputStream(request));
        ByteArrayOutputStream buf = new ByteArrayOutputStream(256);
        DataOutputStream out = new DataOutputStream(buf);

        int op = in.readUnsignedByte();
        int pluginId = in.readInt();

        switch (op) {
            case OP_IS_SCHEME_SUPPORTED: {
                UUID uuid = readUuid(in);
                boolean ok = false;
                try {
                    ok = MediaDrm.isCryptoSchemeSupported(uuid);
                } catch (Throwable ignored) { }
                out.writeInt(STATUS_OK);
                out.writeByte(ok ? 1 : 0);
                break;
            }
            case OP_IS_MIME_SUPPORTED: {
                String mime = readUtf8(in);
                boolean ok = false;
                if (mime.isEmpty()) {
                    ok = true;
                } else {
                    try {
                        ok = MediaDrm.isCryptoSchemeSupported(WIDEVINE_UUID, mime)
                                || MediaDrm.isCryptoSchemeSupported(CLEARKEY_UUID, mime);
                    } catch (Throwable ignored) { }
                }
                out.writeInt(STATUS_OK);
                out.writeByte(ok ? 1 : 0);
                break;
            }
            case OP_CREATE_PLUGIN: {
                UUID uuid = readUuid(in);
                readUtf8(in); // appPackageName (informational)
                try {
                    MediaDrm drm = new MediaDrm(uuid);
                    int assigned;
                    synchronized (this) {
                        long now = System.currentTimeMillis();
                        pruneIdleLocked(now);
                        assigned = nextPluginId++;
                        if (nextPluginId <= 0) nextPluginId = 1;
                        plugins.put(assigned, new PluginEntry(assigned, drm, now));
                    }
                    out.writeInt(STATUS_OK);
                    out.writeInt(assigned);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    out.writeInt(0);
                }
                break;
            }
            case OP_DESTROY_PLUGIN: {
                PluginEntry removed;
                synchronized (this) {
                    removed = plugins.remove(pluginId);
                }
                if (removed != null) closeDrm(removed.drm);
                out.writeInt(STATUS_OK);
                break;
            }
            case OP_GET_PROP_STRING: {
                String name = readUtf8(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeUtf8(out, "");
                    break;
                }
                try {
                    String val = entry.drm.getPropertyString(name);
                    out.writeInt(STATUS_OK);
                    writeUtf8(out, val);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeUtf8(out, "");
                }
                break;
            }
            case OP_GET_PROP_BYTES: {
                String name = readUtf8(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeBytes(out, null);
                    break;
                }
                try {
                    byte[] val = entry.drm.getPropertyByteArray(name);
                    out.writeInt(STATUS_OK);
                    writeBytes(out, val);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeBytes(out, null);
                }
                break;
            }
            case OP_SET_PROP_STRING: {
                String name = readUtf8(in);
                String val = readUtf8(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.setPropertyString(name, val);
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_SET_PROP_BYTES: {
                String name = readUtf8(in);
                byte[] val = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.setPropertyByteArray(name, val);
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_OPEN_SESSION: {
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeBytes(out, null);
                    break;
                }
                try {
                    byte[] sid = entry.drm.openSession();
                    out.writeInt(STATUS_OK);
                    writeBytes(out, sid);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeBytes(out, null);
                }
                break;
            }
            case OP_CLOSE_SESSION: {
                byte[] sid = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.closeSession(sid);
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_GET_KEY_REQUEST: {
                byte[] scope = readBytes(in);
                byte[] initData = readBytes(in);
                String mime = readUtf8(in);
                int hidlKeyType = in.readInt();
                int optCount = in.readInt();
                if (optCount < 0 || optCount > 256) throw new IOException("Invalid optionalParameters count");
                HashMap<String, String> opts = optCount == 0 ? null : new HashMap<>(optCount);
                for (int i = 0; i < optCount; i++) {
                    String k = readUtf8(in);
                    String v = readUtf8(in);
                    opts.put(k, v);
                }
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeBytes(out, null);
                    out.writeInt(3);
                    writeUtf8(out, "");
                    break;
                }
                // HIDL KeyType: 0=OFFLINE, 1=STREAMING, 2=RELEASE.
                int javaKeyType = (hidlKeyType == 0) ? MediaDrm.KEY_TYPE_OFFLINE
                        : (hidlKeyType == 2) ? MediaDrm.KEY_TYPE_RELEASE
                        : MediaDrm.KEY_TYPE_STREAMING;
                try {
                    MediaDrm.KeyRequest req = entry.drm.getKeyRequest(scope, initData, mime, javaKeyType, opts);
                    int reqType = req.getRequestType();
                    int hidlReqType = (reqType >= 0 && reqType <= 2) ? reqType : 3;
                    out.writeInt(STATUS_OK);
                    writeBytes(out, req.getData());
                    out.writeInt(hidlReqType);
                    writeUtf8(out, req.getDefaultUrl());
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeBytes(out, null);
                    out.writeInt(3);
                    writeUtf8(out, "");
                }
                break;
            }
            case OP_PROVIDE_KEY_RESPONSE: {
                byte[] scope = readBytes(in);
                byte[] resp = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeBytes(out, null);
                    break;
                }
                try {
                    byte[] keySetId = entry.drm.provideKeyResponse(scope, resp);
                    out.writeInt(STATUS_OK);
                    writeBytes(out, keySetId);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeBytes(out, null);
                }
                break;
            }
            case OP_REMOVE_KEYS: {
                byte[] sid = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.removeKeys(sid);
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_RESTORE_KEYS: {
                byte[] sid = readBytes(in);
                byte[] keySetId = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.restoreKeys(sid, keySetId);
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_QUERY_KEY_STATUS: {
                byte[] sid = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    out.writeInt(0);
                    break;
                }
                try {
                    HashMap<String, String> info = entry.drm.queryKeyStatus(sid);
                    out.writeInt(STATUS_OK);
                    out.writeInt(info == null ? 0 : info.size());
                    if (info != null) {
                        for (Map.Entry<String, String> e : info.entrySet()) {
                            writeUtf8(out, e.getKey());
                            writeUtf8(out, e.getValue());
                        }
                    }
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    out.writeInt(0);
                }
                break;
            }
            case OP_GET_PROVISION_REQUEST: {
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeBytes(out, null);
                    writeUtf8(out, "");
                    break;
                }
                try {
                    MediaDrm.ProvisionRequest req = entry.drm.getProvisionRequest();
                    out.writeInt(STATUS_OK);
                    writeBytes(out, req.getData());
                    writeUtf8(out, req.getDefaultUrl());
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeBytes(out, null);
                    writeUtf8(out, "");
                }
                break;
            }
            case OP_PROVIDE_PROVISION_RESPONSE: {
                byte[] resp = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.provideProvisionResponse(resp);
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_GET_SECURE_STOPS: {
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    out.writeInt(0);
                    break;
                }
                try {
                    List<byte[]> stops = entry.drm.getSecureStops();
                    out.writeInt(STATUS_OK);
                    out.writeInt(stops == null ? 0 : stops.size());
                    if (stops != null) {
                        for (byte[] s : stops) writeBytes(out, s);
                    }
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    out.writeInt(0);
                }
                break;
            }
            case OP_GET_SECURE_STOP: {
                byte[] id = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeBytes(out, null);
                    break;
                }
                try {
                    byte[] stop = entry.drm.getSecureStop(id);
                    out.writeInt(STATUS_OK);
                    writeBytes(out, stop);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeBytes(out, null);
                }
                break;
            }
            case OP_RELEASE_ALL_SECURE_STOPS: {
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.releaseAllSecureStops();
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_RELEASE_SECURE_STOP: {
                byte[] id = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    break;
                }
                try {
                    entry.drm.releaseSecureStops(id);
                    out.writeInt(STATUS_OK);
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                }
                break;
            }
            case OP_CRYPTO_OP: {
                int mode = in.readUnsignedByte();
                byte[] sid = readBytes(in);
                String cipherAlg = readUtf8(in);
                String macAlg = readUtf8(in);
                byte[] keyId = readBytes(in);
                byte[] input = readBytes(in);
                byte[] ivOrSig = readBytes(in);
                PluginEntry entry = getPlugin(pluginId);
                if (entry == null) {
                    out.writeInt(STATUS_INVALID_STATE);
                    writeBytes(out, null);
                    out.writeByte(0);
                    break;
                }
                try {
                    MediaDrm.CryptoSession cs = entry.drm.getCryptoSession(sid, cipherAlg, macAlg);
                    if (mode == 1) {
                        byte[] res = cs.encrypt(keyId, input, ivOrSig);
                        out.writeInt(STATUS_OK);
                        writeBytes(out, res);
                        out.writeByte(0);
                    } else if (mode == 2) {
                        byte[] res = cs.decrypt(keyId, input, ivOrSig);
                        out.writeInt(STATUS_OK);
                        writeBytes(out, res);
                        out.writeByte(0);
                    } else if (mode == 3) {
                        byte[] sig = cs.sign(keyId, input);
                        out.writeInt(STATUS_OK);
                        writeBytes(out, sig);
                        out.writeByte(0);
                    } else if (mode == 4) {
                        boolean match = cs.verify(keyId, input, ivOrSig);
                        out.writeInt(STATUS_OK);
                        writeBytes(out, null);
                        out.writeByte(match ? 1 : 0);
                    } else {
                        out.writeInt(STATUS_BAD_VALUE);
                        writeBytes(out, null);
                        out.writeByte(0);
                    }
                } catch (Throwable t) {
                    out.writeInt(mapError(t));
                    writeBytes(out, null);
                    out.writeByte(0);
                }
                break;
            }
            default:
                out.writeInt(STATUS_CANNOT_HANDLE);
                break;
        }
        out.flush();
        return buf.toByteArray();
    }

    @Override
    public synchronized void close() {
        for (PluginEntry entry : plugins.values()) {
            closeDrm(entry.drm);
        }
        plugins.clear();
    }
}
