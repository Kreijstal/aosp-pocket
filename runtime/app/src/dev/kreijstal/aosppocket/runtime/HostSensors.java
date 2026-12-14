// SPDX-License-Identifier: GPL-3.0-only
package dev.kreijstal.aosppocket.runtime;

import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.TriggerEvent;
import android.hardware.TriggerEventListener;
import android.net.LocalSocket;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Host Android SensorManager passthrough for the guest ISensors@1.0 HAL.
 * Uses only public Android SDK SensorManager APIs and keeps sensor subscriptions
 * strictly on-demand while guest listeners are active.
 */
final class HostSensors {
    private static final String TAG = "PocketHostSensors";
    private static final int CMD_ACTIVATE = 1;
    private static final int CMD_DEACTIVATE = 2;
    private static final int CMD_BATCH = 3;
    // Android 12+ enforces a 200 Hz (5000 us) cap for ordinary apps without HIGH_SAMPLING_RATE_SENSORS.
    private static final int MIN_HOST_CONTINUOUS_US = 5000;
    private static final int MAX_HOST_LATENCY_US = 1_000_000;
    private static final int MAX_EVENT_VALUES = 16;

    private static final class Entry {
        final int handle;
        final Sensor sensor;
        final String name;
        final String vendor;
        final String stringType;
        final int type;
        final int version;
        final int minDelay;
        final int maxDelay;
        final int flags;
        final int reportingMode;
        final float maxRange;
        final float resolution;
        final float power;

        Entry(int handle, Sensor sensor, String name, String vendor, String stringType,
              int type, int version, int minDelay, int maxDelay, int flags, int reportingMode,
              float maxRange, float resolution, float power) {
            this.handle = handle;
            this.sensor = sensor;
            this.name = name;
            this.vendor = vendor;
            this.stringType = stringType;
            this.type = type;
            this.version = version;
            this.minDelay = minDelay;
            this.maxDelay = maxDelay;
            this.flags = flags;
            this.reportingMode = reportingMode;
            this.maxRange = maxRange;
            this.resolution = resolution;
            this.power = power;
        }
    }

    private final Context context;
    private List<Entry> snapshot;

    HostSensors(Context context) {
        this.context = context.getApplicationContext();
    }

    private synchronized List<Entry> entries() {
        if (snapshot != null) return snapshot;
        List<Entry> list = new ArrayList<>();
        SensorManager manager = (SensorManager) context.getSystemService(Context.SENSOR_SERVICE);
        if (manager != null) {
            List<Sensor> all = manager.getSensorList(Sensor.TYPE_ALL);
            Set<String> seenTypeName = new HashSet<>();
            int nextHandle = 1;
            if (all != null) {
                for (Sensor s : all) {
                    if (s == null) continue;
                    int type = s.getType();
                    if (type <= 0) continue;
                    int reportingMode = s.getReportingMode();
                    if (reportingMode < Sensor.REPORTING_MODE_CONTINUOUS
                            || reportingMode > Sensor.REPORTING_MODE_SPECIAL_TRIGGER) {
                        reportingMode = Sensor.REPORTING_MODE_CONTINUOUS;
                    }
                    boolean wakeUp = s.isWakeUpSensor();
                    int flags = (reportingMode << 1) | (wakeUp ? 1 : 0);

                    int minDelay;
                    int maxDelay;
                    if (reportingMode == Sensor.REPORTING_MODE_ONE_SHOT) {
                        minDelay = -1;
                        maxDelay = 0;
                    } else if (reportingMode == Sensor.REPORTING_MODE_ON_CHANGE) {
                        minDelay = 0;
                        maxDelay = Math.max(0, s.getMaxDelay());
                    } else if (reportingMode == Sensor.REPORTING_MODE_SPECIAL_TRIGGER) {
                        minDelay = 0;
                        maxDelay = 0;
                    } else {
                        minDelay = Math.max(MIN_HOST_CONTINUOUS_US, s.getMinDelay());
                        maxDelay = Math.max(minDelay, s.getMaxDelay());
                    }

                    int handle = nextHandle++;
                    String baseName = s.getName() != null ? s.getName() : ("Sensor " + type);
                    String name = baseName;
                    String key = type + "\0" + name;
                    if (seenTypeName.contains(key)) {
                        name = wakeUp ? (baseName + " (Wake-up)") : (baseName + " #" + handle);
                        key = type + "\0" + name;
                        if (seenTypeName.contains(key)) {
                            name = baseName + " #" + handle;
                            key = type + "\0" + name;
                        }
                    }
                    seenTypeName.add(key);

                    String vendor = s.getVendor() != null ? s.getVendor() : "";
                    String stringType = s.getStringType() != null ? s.getStringType() : "";
                    float maxRange = Float.isFinite(s.getMaximumRange()) ? s.getMaximumRange() : 0f;
                    float resolution = Float.isFinite(s.getResolution()) ? s.getResolution() : 0f;
                    float power = Float.isFinite(s.getPower()) ? s.getPower() : 0f;

                    list.add(new Entry(
                            handle, s, name, vendor, stringType,
                            type, Math.max(1, s.getVersion()), minDelay, maxDelay, flags, reportingMode,
                            maxRange, resolution, power));
                }
            }
        }
        snapshot = list;
        return snapshot;
    }

    private static void writeUtf8(DataOutputStream out, String value) throws IOException {
        byte[] bytes = value == null ? new byte[0] : value.getBytes(StandardCharsets.UTF_8);
        out.writeInt(bytes.length);
        out.write(bytes);
    }

    byte[] listBytes() throws IOException {
        List<Entry> list = entries();
        ByteArrayOutputStream buffer = new ByteArrayOutputStream(list.size() * 96 + 16);
        DataOutputStream out = new DataOutputStream(buffer);
        out.writeInt(list.size());
        for (Entry e : list) {
            out.writeInt(e.handle);
            out.writeInt(e.type);
            out.writeInt(e.version);
            out.writeInt(e.minDelay);
            out.writeInt(e.maxDelay);
            out.writeInt(e.flags);
            out.writeFloat(e.maxRange);
            out.writeFloat(e.resolution);
            out.writeFloat(e.power);
            writeUtf8(out, e.name);
            writeUtf8(out, e.vendor);
            writeUtf8(out, e.stringType);
        }
        out.flush();
        return buffer.toByteArray();
    }

    void startStream(LocalSocket peer, DataInputStream in, DataOutputStream out, Runnable onClose) {
        List<Entry> list = entries();
        Map<Integer, Entry> byHandle = new HashMap<>(list.size() * 2);
        for (Entry e : list) byHandle.put(e.handle, e);

        Thread worker = new Thread(() -> runStream(byHandle, peer, in, out, onClose), "PocketSensorStream");
        worker.setDaemon(true);
        worker.start();
    }

    private void runStream(Map<Integer, Entry> byHandle, LocalSocket peer,
                           DataInputStream in, DataOutputStream out, Runnable onClose) {
        SensorManager manager = (SensorManager) context.getSystemService(Context.SENSOR_SERVICE);
        HandlerThread eventThread = new HandlerThread("PocketSensorEvents");
        eventThread.start();
        Handler eventHandler = new Handler(eventThread.getLooper());

        final Object outLock = new Object();
        final Object stateLock = new Object();
        final Map<Integer, SensorEventListener> activeListeners = new HashMap<>();
        final Map<Integer, TriggerEventListener> activeTriggers = new HashMap<>();
        final Map<Integer, int[]> batchParams = new HashMap<>();
        final boolean[] streamClosed = new boolean[] { false };

        try {
            peer.setSoTimeout(0);
            while (!streamClosed[0]) {
                int cmd;
                try {
                    cmd = in.readUnsignedByte();
                } catch (EOFException eof) {
                    break;
                }
                int handle = in.readInt();
                int periodUs = in.readInt();
                int latencyUs = in.readInt();

                Entry entry = byHandle.get(handle);
                if (entry == null || manager == null) continue;

                if (cmd == CMD_BATCH) {
                    synchronized (stateLock) {
                        batchParams.put(handle, new int[] { periodUs, latencyUs });
                        if (activeListeners.containsKey(handle)) {
                            registerEntryLocked(manager, entry, periodUs, latencyUs,
                                    eventHandler, activeListeners, out, outLock, peer, streamClosed);
                        }
                    }
                } else if (cmd == CMD_ACTIVATE) {
                    synchronized (stateLock) {
                        int[] saved = batchParams.get(handle);
                        int usePeriod = periodUs > 0 ? periodUs : (saved != null ? saved[0] : 20000);
                        int useLatency = latencyUs >= 0 ? latencyUs : (saved != null ? saved[1] : 0);
                        batchParams.put(handle, new int[] { usePeriod, useLatency });
                        if (entry.reportingMode == Sensor.REPORTING_MODE_ONE_SHOT) {
                            registerTriggerLocked(manager, entry, activeTriggers,
                                    stateLock, out, outLock, peer, streamClosed);
                        } else {
                            registerEntryLocked(manager, entry, usePeriod, useLatency,
                                    eventHandler, activeListeners, out, outLock, peer, streamClosed);
                        }
                    }
                } else if (cmd == CMD_DEACTIVATE) {
                    synchronized (stateLock) {
                        SensorEventListener listener = activeListeners.remove(handle);
                        if (listener != null) {
                            try { manager.unregisterListener(listener); } catch (Throwable ignored) { }
                        }
                        TriggerEventListener trigger = activeTriggers.remove(handle);
                        if (trigger != null) {
                            try { manager.cancelTriggerSensor(trigger, entry.sensor); } catch (Throwable ignored) { }
                        }
                    }
                }
            }
        } catch (IOException ignored) {
            // Guest closed the stream socket or session ended.
        } catch (Throwable t) {
            Log.w(TAG, "Sensor stream stopped: " + t.getClass().getSimpleName());
        } finally {
            streamClosed[0] = true;
            if (manager != null) {
                synchronized (stateLock) {
                    for (SensorEventListener l : activeListeners.values()) {
                        try { manager.unregisterListener(l); } catch (Throwable ignored) { }
                    }
                    activeListeners.clear();
                    for (Map.Entry<Integer, TriggerEventListener> e : activeTriggers.entrySet()) {
                        Entry entry = byHandle.get(e.getKey());
                        if (entry != null) {
                            try { manager.cancelTriggerSensor(e.getValue(), entry.sensor); } catch (Throwable ignored) { }
                        }
                    }
                    activeTriggers.clear();
                }
            }
            eventThread.quitSafely();
            onClose.run();
        }
    }

    private static void registerEntryLocked(
            SensorManager manager, Entry entry, int periodUs, int latencyUs,
            Handler handler, Map<Integer, SensorEventListener> activeListeners,
            DataOutputStream out, Object outLock, LocalSocket peer, boolean[] streamClosed) {
        SensorEventListener previous = activeListeners.remove(entry.handle);
        if (previous != null) {
            try { manager.unregisterListener(previous); } catch (Throwable ignored) { }
        }
        int hostPeriodUs = (entry.reportingMode == Sensor.REPORTING_MODE_CONTINUOUS)
                ? Math.max(MIN_HOST_CONTINUOUS_US, periodUs)
                : Math.max(0, periodUs);
        int hostLatencyUs = Math.max(0, Math.min(latencyUs, MAX_HOST_LATENCY_US));
        SensorEventListener listener = new SensorEventListener() {
            @Override
            public void onAccuracyChanged(Sensor sensor, int accuracy) { }

            @Override
            public void onSensorChanged(SensorEvent event) {
                if (streamClosed[0]) return;
                writeEvent(out, outLock, peer, streamClosed,
                        entry.handle, entry.type, event.accuracy, event.timestamp, event.values);
            }
        };
        try {
            boolean ok = manager.registerListener(listener, entry.sensor, hostPeriodUs, hostLatencyUs, handler);
            if (ok) {
                activeListeners.put(entry.handle, listener);
            }
        } catch (SecurityException | IllegalArgumentException denied) {
            Log.w(TAG, "Host refused sensor handle=" + entry.handle + " type=" + entry.type + ": " + denied.getMessage());
        }
    }

    private static void registerTriggerLocked(
            SensorManager manager, Entry entry, Map<Integer, TriggerEventListener> activeTriggers,
            Object stateLock, DataOutputStream out, Object outLock, LocalSocket peer, boolean[] streamClosed) {
        TriggerEventListener previous = activeTriggers.remove(entry.handle);
        if (previous != null) {
            try { manager.cancelTriggerSensor(previous, entry.sensor); } catch (Throwable ignored) { }
        }
        TriggerEventListener listener = new TriggerEventListener() {
            @Override
            public void onTrigger(TriggerEvent event) {
                synchronized (stateLock) {
                    activeTriggers.remove(entry.handle);
                }
                if (streamClosed[0]) return;
                float[] vals = (event != null && event.values != null && event.values.length > 0)
                        ? event.values : new float[] { 1.0f };
                long ts = event != null ? event.timestamp : android.os.SystemClock.elapsedRealtimeNanos();
                writeEvent(out, outLock, peer, streamClosed,
                        entry.handle, entry.type, SensorManager.SENSOR_STATUS_ACCURACY_HIGH, ts, vals);
            }
        };
        try {
            if (manager.requestTriggerSensor(listener, entry.sensor)) {
                activeTriggers.put(entry.handle, listener);
            }
        } catch (SecurityException | IllegalArgumentException denied) {
            Log.w(TAG, "Host refused trigger sensor handle=" + entry.handle + " type=" + entry.type);
        }
    }

    private static void writeEvent(
            DataOutputStream out, Object outLock, LocalSocket peer, boolean[] streamClosed,
            int handle, int type, int accuracy, long timestampNs, float[] values) {
        int count = values == null ? 0 : Math.min(values.length, MAX_EVENT_VALUES);
        synchronized (outLock) {
            if (streamClosed[0]) return;
            try {
                out.writeInt(handle);
                out.writeInt(type);
                out.writeInt(accuracy);
                out.writeInt(count);
                out.writeLong(timestampNs);
                for (int i = 0; i < count; i++) {
                    out.writeFloat(values[i]);
                }
                out.flush();
            } catch (IOException io) {
                streamClosed[0] = true;
                try { peer.close(); } catch (IOException ignored) { }
            }
        }
    }
}
