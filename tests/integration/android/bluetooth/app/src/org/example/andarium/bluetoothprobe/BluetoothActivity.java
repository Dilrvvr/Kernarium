// SPDX-License-Identifier: Apache-2.0
package org.example.andarium.bluetoothprobe;

import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothSocket;
import android.bluetooth.BluetoothStatusCodes;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanRecord;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelUuid;
import android.os.SystemClock;
import android.util.SparseArray;
import android.view.WindowManager;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;

/**
 * A foreground Bluetooth LE client over the platform's own scanner and GATT client. It does what an application
 * does (scan, classic discovery, connect, discover services, read, write, subscribe, reliable writes, bursts of
 * writes without response, bonding, an RFCOMM connect) and records what Android delivers, in order, with times.
 * The harness drives it with broadcasts to ACTION and reads files/state.json through run-as; see README.md.
 *
 * <p>Everything runs on the main thread (the GATT callbacks are given its handler), so the state needs no locks.
 *
 * <p>Commands, all with the string extra "cmd"; UUIDs are the full text or four hexadecimal digits:
 * <ul>
 * <li>"reset": forget the events, the scan results and the discovery results (a GATT connection stays);
 * <li>"dump" (string "nonce"): write files/state.json, which carries the nonce;
 * <li>"scan" (string "mode" of "low-latency" or "low-power", boolean "filter" to scan with an empty filter list):
 *     start an LE scan; "stopscan" stops it;
 * <li>"discovery": start classic discovery; "canceldiscovery" ends it;
 * <li>"connect" (string "address", boolean "auto"): connectGatt over LE; "disconnect"; "close";
 * <li>"discover": discoverServices; "mtu" (int "size"): requestMtu; "rssi": readRemoteRssi;
 * <li>"read" (strings "svc", "chr"); "write" (strings "svc", "chr", "hex", "type" of "response", "none" or
 *     "signed"); "readdesc" and "writedesc" (strings "svc", "chr", "desc", and "hex" for a write);
 * <li>"notify" (strings "svc", "chr", "mode" of "notify", "indicate" or "off"): set the local registration and
 *     write the Client Characteristic Configuration descriptor;
 * <li>"rwrite" (strings "svc", "chr", "hex"): a reliable write of one value;
 * <li>"burst" (strings "svc", "chr", ints "count", "size"): writes without response, each carrying its number
 *     (four bytes, big endian) first, one after the completion of the last;
 * <li>"bond" (string "address"): createBond; "rfcomm" (string "address"): an RFCOMM connect.
 * </ul>
 */
public class BluetoothActivity extends Activity {
    static final String ACTION = "org.example.andarium.bluetoothprobe.COMMAND";
    private static final int MAXIMUM_EVENTS = 50000;
    private static final int SCREEN_LINES = 14;
    private static final String BASE_SUFFIX = "-0000-1000-8000-00805f9b34fb";
    private static final UUID CCCD = uuid("2902");
    private static final UUID RFCOMM_SERVICE = uuid("1101");
    private static final long BUSY_RETRY_MS = 5;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final List<JSONObject> events = new ArrayList<>();
    private final Map<String, JSONObject> peers = new LinkedHashMap<>();
    private final Map<String, JSONObject> found = new LinkedHashMap<>();
    private final List<String> screenLines = new ArrayList<>();
    private TextView screen;
    private BluetoothAdapter adapter;
    private boolean managerPresent;
    private BluetoothLeScanner scanner;
    private boolean scanning;
    private long scanResults;
    private long scanFirstMs;
    private long scanLastMs;
    private final List<Integer> scanFailures = new ArrayList<>();
    private boolean discovering;
    private long discoveryStartedMs;
    private long discoveryFinishedMs;
    private int discoveriesStarted;
    private int discoveriesFinished;
    private BluetoothGatt gatt;
    private int connectionState = -1;
    private int mtu = 23;
    private boolean rediscover = true;
    // A reliable write waits for its write to complete before it is executed.
    private boolean executeAfterWrite;
    // The burst of writes without response.
    private BluetoothGattCharacteristic burstCharacteristic;
    private int burstTotal;
    private int burstSize;
    private int burstSent;
    private int burstCompleted;
    private int burstBusy;
    private int burstFailed;
    private boolean burstWaiting;
    private long burstFirstMs;
    private long burstLastMs;
    private String failure = "";

    private final ScanCallback scanCallback = new ScanCallback() {
        @Override public void onScanResult(int callbackType, ScanResult result) {
            scanResult(result);
        }

        @Override public void onScanFailed(int errorCode) {
            scanFailures.add(errorCode);
            record("scanFailed", "code", errorCode);
        }
    };

    private final BluetoothGattCallback gattCallback = new BluetoothGattCallback() {
        @Override public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
            connectionState = newState;
            record("connection", "status", status, "state", newState);
        }

        @Override public void onServicesDiscovered(BluetoothGatt g, int status) {
            record("services", "status", status, "count", g.getServices().size());
        }

        @Override public void onServiceChanged(BluetoothGatt g) {
            record("serviceChanged");
            if (rediscover) {
                record("call", "what", "discover", "result", g.discoverServices() ? 1 : 0);
            }
        }

        @Override public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] value,
                int status) {
            record("read", "chr", c.getUuid().toString(), "instance", c.getInstanceId(), "status", status,
                    "value", hex(value));
        }

        @Override public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
            record("write", "chr", c.getUuid().toString(), "status", status);
            if (executeAfterWrite) {
                executeAfterWrite = false;
                record("call", "what", "execute", "result", status == 0 && g.executeReliableWrite() ? 1 : 0);
            }
            if (burstWaiting) {
                burstWaiting = false;
                burstLastMs = now();
                if (status == 0) {
                    burstCompleted++;
                    pumpBurst();
                } else {
                    burstFailed++;
                    burstCharacteristic = null;
                }
            }
        }

        @Override public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c,
                byte[] value) {
            record("changed", "chr", c.getUuid().toString(), "value", hex(value));
        }

        @Override public void onDescriptorRead(BluetoothGatt g, BluetoothGattDescriptor d, int status,
                byte[] value) {
            record("descRead", "desc", d.getUuid().toString(), "chr", d.getCharacteristic().getUuid().toString(),
                    "status", status, "value", hex(value));
        }

        @Override public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor d, int status) {
            record("descWrite", "desc", d.getUuid().toString(), "chr", d.getCharacteristic().getUuid().toString(),
                    "status", status);
        }

        @Override public void onReliableWriteCompleted(BluetoothGatt g, int status) {
            record("reliable", "status", status);
        }

        @Override public void onReadRemoteRssi(BluetoothGatt g, int rssi, int status) {
            record("rssi", "rssi", rssi, "status", status);
        }

        @Override public void onMtuChanged(BluetoothGatt g, int size, int status) {
            if (status == 0) {
                mtu = size;
            }
            record("mtu", "mtu", size, "status", status);
        }
    };

    private final BroadcastReceiver systemReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            String action = intent.getAction();
            if (action == null) {
                return;
            }
            switch (action) {
                case BluetoothAdapter.ACTION_STATE_CHANGED:
                    record("adapterState", "state", intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, -1));
                    break;
                case BluetoothAdapter.ACTION_DISCOVERY_STARTED:
                    discovering = true;
                    discoveryStartedMs = now();
                    discoveriesStarted++;
                    record("discoveryStarted");
                    break;
                case BluetoothAdapter.ACTION_DISCOVERY_FINISHED:
                    discovering = false;
                    discoveryFinishedMs = now();
                    discoveriesFinished++;
                    record("discoveryFinished");
                    break;
                case BluetoothDevice.ACTION_FOUND:
                    deviceFound(intent);
                    break;
                case BluetoothDevice.ACTION_BOND_STATE_CHANGED:
                    BluetoothDevice device = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE,
                            BluetoothDevice.class);
                    record("bond", "address", device == null ? "" : device.getAddress(),
                            "state", intent.getIntExtra(BluetoothDevice.EXTRA_BOND_STATE, -1),
                            "previous", intent.getIntExtra(BluetoothDevice.EXTRA_PREVIOUS_BOND_STATE, -1));
                    break;
                default:
                    break;
            }
        }
    };

    private final BroadcastReceiver commandReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            try {
                command(intent);
            } catch (RuntimeException | JSONException | IOException problem) {
                failure = String.valueOf(problem);
                showLine("command failed: " + problem);
            }
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setShowWhenLocked(true);
        setTurnScreenOn(true);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        screen = new TextView(this);
        screen.setTypeface(Typeface.MONOSPACE);
        screen.setTextSize(11);
        screen.setPadding(16, 48, 16, 16);
        setContentView(screen);
        BluetoothManager manager = getSystemService(BluetoothManager.class);
        managerPresent = manager != null;
        adapter = manager == null ? null : manager.getAdapter();
        IntentFilter system = new IntentFilter();
        system.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        system.addAction(BluetoothAdapter.ACTION_DISCOVERY_STARTED);
        system.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
        system.addAction(BluetoothDevice.ACTION_FOUND);
        system.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
        registerReceiver(systemReceiver, system, Context.RECEIVER_EXPORTED);
        registerReceiver(commandReceiver, new IntentFilter(ACTION), Context.RECEIVER_EXPORTED);
        showLine("ready, adapter " + (adapter == null ? "none" : "state " + adapter.getState()));
    }

    @Override
    protected void onDestroy() {
        unregisterReceiver(systemReceiver);
        unregisterReceiver(commandReceiver);
        super.onDestroy();
    }

    // ---- Recording.

    private static long now() {
        return SystemClock.elapsedRealtime();
    }

    private static UUID uuid(String text) {
        return UUID.fromString(text.length() <= 8 ? String.format("%8s", text).replace(' ', '0') + BASE_SUFFIX : text);
    }

    private static String hex(byte[] value) {
        if (value == null) {
            return "";
        }
        StringBuilder text = new StringBuilder(value.length * 2);
        for (byte item : value) {
            text.append(String.format("%02x", item & 0xff));
        }
        return text.toString();
    }

    private static byte[] bytes(String text) {
        if (text == null) {
            return new byte[0];
        }
        byte[] value = new byte[text.length() / 2];
        for (int i = 0; i < value.length; i++) {
            value[i] = (byte) Integer.parseInt(text.substring(2 * i, 2 * i + 2), 16);
        }
        return value;
    }

    /** An event of kind `kind` with the given name and value pairs, and the time since boot in milliseconds. */
    private void record(String kind, Object... pairs) {
        try {
            JSONObject entry = new JSONObject();
            entry.put("k", kind);
            entry.put("t", now());
            for (int i = 0; i + 1 < pairs.length; i += 2) {
                entry.put((String) pairs[i], pairs[i + 1]);
            }
            if (events.size() < MAXIMUM_EVENTS) {
                events.add(entry);
            }
        } catch (JSONException problem) {
            throw new IllegalStateException(problem);
        }
        showLine(kind + (pairs.length >= 2 ? " " + pairs[0] + "=" + pairs[1] : ""));
    }

    private void showLine(String line) {
        screenLines.add(line);
        while (screenLines.size() > SCREEN_LINES) {
            screenLines.remove(0);
        }
        if (screen != null) {
            screen.setText(String.join("\n", screenLines));
        }
    }

    // ---- What the scanner and discovery deliver.

    private void scanResult(ScanResult result) {
        long time = now();
        if (scanResults == 0) {
            scanFirstMs = time;
        }
        scanResults++;
        scanLastMs = time;
        BluetoothDevice device = result.getDevice();
        String address = device.getAddress();
        try {
            JSONObject peer = peers.get(address);
            if (peer == null) {
                peer = new JSONObject();
                peer.put("address", address);
                peer.put("count", 0);
                peer.put("rssiMin", result.getRssi());
                peer.put("rssiMax", result.getRssi());
                peer.put("connectable", result.isConnectable());
                peer.put("firstMs", time);
                ScanRecord scanRecord = result.getScanRecord();
                if (scanRecord != null) {
                    peer.put("raw", hex(scanRecord.getBytes()));
                    peer.put("localName", scanRecord.getDeviceName());
                    peer.put("txPower", scanRecord.getTxPowerLevel());
                    peer.put("flags", scanRecord.getAdvertiseFlags());
                    JSONArray uuids = new JSONArray();
                    List<ParcelUuid> serviceUuids = scanRecord.getServiceUuids();
                    if (serviceUuids != null) {
                        for (ParcelUuid item : serviceUuids) {
                            uuids.put(item.getUuid().toString());
                        }
                    }
                    peer.put("serviceUuids", uuids);
                    JSONObject manufacturer = new JSONObject();
                    SparseArray<byte[]> data = scanRecord.getManufacturerSpecificData();
                    for (int i = 0; i < data.size(); i++) {
                        manufacturer.put(String.valueOf(data.keyAt(i)), hex(data.valueAt(i)));
                    }
                    peer.put("manufacturer", manufacturer);
                    JSONObject serviceData = new JSONObject();
                    for (Map.Entry<ParcelUuid, byte[]> item : scanRecord.getServiceData().entrySet()) {
                        serviceData.put(item.getKey().getUuid().toString(), hex(item.getValue()));
                    }
                    peer.put("serviceData", serviceData);
                }
                peers.put(address, peer);
            }
            peer.put("count", peer.getInt("count") + 1);
            peer.put("rssiMin", Math.min(peer.getInt("rssiMin"), result.getRssi()));
            peer.put("rssiMax", Math.max(peer.getInt("rssiMax"), result.getRssi()));
            peer.put("lastMs", time);
        } catch (JSONException problem) {
            throw new IllegalStateException(problem);
        }
    }

    private void deviceFound(Intent intent) {
        BluetoothDevice device = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE, BluetoothDevice.class);
        if (device == null) {
            return;
        }
        try {
            JSONObject entry = new JSONObject();
            entry.put("address", device.getAddress());
            entry.put("name", intent.getStringExtra(BluetoothDevice.EXTRA_NAME));
            entry.put("rssi", intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, Short.MIN_VALUE));
            entry.put("atMs", now());
            found.put(device.getAddress(), entry);
        } catch (JSONException problem) {
            throw new IllegalStateException(problem);
        }
        record("found", "address", device.getAddress());
    }

    // ---- Commands.

    private void command(Intent intent) throws JSONException, IOException {
        String name = intent.getStringExtra("cmd");
        if (name == null) {
            return;
        }
        switch (name) {
            case "reset":
                events.clear();
                peers.clear();
                found.clear();
                scanResults = 0;
                scanFailures.clear();
                failure = "";
                break;
            case "dump":
                writeState(String.valueOf(intent.getStringExtra("nonce")));
                break;
            case "scan":
                startScan(intent);
                break;
            case "stopscan":
                if (scanner != null && scanning) {
                    scanner.stopScan(scanCallback);
                }
                scanning = false;
                break;
            case "discovery":
                call("discovery", adapter != null && adapter.startDiscovery() ? 1 : 0);
                break;
            case "canceldiscovery":
                call("canceldiscovery", adapter != null && adapter.cancelDiscovery() ? 1 : 0);
                break;
            case "connect":
                connect(intent);
                break;
            case "disconnect":
                if (gatt != null) {
                    gatt.disconnect();
                }
                break;
            case "close":
                if (gatt != null) {
                    gatt.close();
                    gatt = null;
                    connectionState = -1;
                }
                break;
            case "discover":
                call("discover", gatt != null && gatt.discoverServices() ? 1 : 0);
                break;
            case "mtu":
                call("mtu", gatt != null && gatt.requestMtu(intent.getIntExtra("size", 517)) ? 1 : 0);
                break;
            case "rssi":
                call("rssi", gatt != null && gatt.readRemoteRssi() ? 1 : 0);
                break;
            case "read": {
                BluetoothGattCharacteristic characteristic = characteristic(intent);
                call("read", characteristic != null && gatt.readCharacteristic(characteristic) ? 1 : 0);
                break;
            }
            case "write": {
                BluetoothGattCharacteristic characteristic = characteristic(intent);
                call("write", characteristic == null ? -1 : gatt.writeCharacteristic(characteristic,
                        bytes(intent.getStringExtra("hex")), writeType(intent.getStringExtra("type"))));
                break;
            }
            case "readdesc": {
                BluetoothGattDescriptor descriptor = descriptor(intent);
                call("readdesc", descriptor != null && gatt.readDescriptor(descriptor) ? 1 : 0);
                break;
            }
            case "writedesc": {
                BluetoothGattDescriptor descriptor = descriptor(intent);
                call("writedesc", descriptor == null ? -1
                        : gatt.writeDescriptor(descriptor, bytes(intent.getStringExtra("hex"))));
                break;
            }
            case "notify":
                notify(intent);
                break;
            case "rwrite": {
                BluetoothGattCharacteristic characteristic = characteristic(intent);
                if (characteristic == null || !gatt.beginReliableWrite()) {
                    call("rwrite", -1);
                    break;
                }
                int result = gatt.writeCharacteristic(characteristic, bytes(intent.getStringExtra("hex")),
                        BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
                executeAfterWrite = result == BluetoothStatusCodes.SUCCESS;
                call("rwrite", result);
                break;
            }
            case "burst":
                burst(intent);
                break;
            case "bond":
                call("bond", adapter != null && adapter.getRemoteDevice(intent.getStringExtra("address")).createBond()
                        ? 1 : 0);
                break;
            case "rfcomm":
                rfcomm(intent.getStringExtra("address"));
                break;
            default:
                failure = "unknown command " + name;
        }
    }

    private void call(String what, int result) {
        record("call", "what", what, "result", result);
    }

    private void startScan(Intent intent) {
        scanner = adapter == null ? null : adapter.getBluetoothLeScanner();
        if (scanner == null) {
            call("scan", -1);
            return;
        }
        ScanSettings settings = new ScanSettings.Builder()
                .setScanMode("low-power".equals(intent.getStringExtra("mode"))
                        ? ScanSettings.SCAN_MODE_LOW_POWER : ScanSettings.SCAN_MODE_LOW_LATENCY)
                .build();
        scanner.startScan(new ArrayList<>(), settings, scanCallback);
        scanning = true;
        call("scan", 1);
    }

    private void connect(Intent intent) {
        if (adapter == null) {
            call("connect", -1);
            return;
        }
        if (gatt != null) {
            gatt.close();
            gatt = null;
        }
        mtu = 23;
        BluetoothDevice device = adapter.getRemoteDevice(intent.getStringExtra("address"));
        gatt = device.connectGatt(this, intent.getBooleanExtra("auto", false), gattCallback,
                BluetoothDevice.TRANSPORT_LE, BluetoothDevice.PHY_LE_1M_MASK, handler);
        call("connect", gatt == null ? 0 : 1);
    }

    private BluetoothGattCharacteristic characteristic(Intent intent) {
        if (gatt == null) {
            failure = "no GATT connection";
            return null;
        }
        BluetoothGattService service = gatt.getService(uuid(String.valueOf(intent.getStringExtra("svc"))));
        BluetoothGattCharacteristic characteristic = service == null ? null
                : service.getCharacteristic(uuid(String.valueOf(intent.getStringExtra("chr"))));
        if (characteristic == null) {
            failure = "no such characteristic";
        }
        return characteristic;
    }

    private BluetoothGattDescriptor descriptor(Intent intent) {
        BluetoothGattCharacteristic characteristic = characteristic(intent);
        BluetoothGattDescriptor descriptor = characteristic == null ? null
                : characteristic.getDescriptor(uuid(String.valueOf(intent.getStringExtra("desc"))));
        if (characteristic != null && descriptor == null) {
            failure = "no such descriptor";
        }
        return descriptor;
    }

    private static int writeType(String name) {
        if ("none".equals(name)) {
            return BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE;
        }
        if ("signed".equals(name)) {
            return BluetoothGattCharacteristic.WRITE_TYPE_SIGNED;
        }
        return BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT;
    }

    private void notify(Intent intent) {
        BluetoothGattCharacteristic characteristic = characteristic(intent);
        if (characteristic == null) {
            call("notify", -1);
            return;
        }
        String mode = String.valueOf(intent.getStringExtra("mode"));
        boolean on = !"off".equals(mode);
        boolean local = gatt.setCharacteristicNotification(characteristic, on);
        BluetoothGattDescriptor descriptor = characteristic.getDescriptor(CCCD);
        byte[] value = !on ? BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE
                : "indicate".equals(mode) ? BluetoothGattDescriptor.ENABLE_INDICATION_VALUE
                : BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE;
        record("call", "what", "notify", "local", local ? 1 : 0,
                "result", descriptor == null ? -1 : gatt.writeDescriptor(descriptor, value));
    }

    // ---- A burst of writes without response: the Bluetooth stack takes one write at a time, so each starts
    // when the last one has completed, and a refusal for being busy is tried again shortly.

    private void burst(Intent intent) {
        burstCharacteristic = characteristic(intent);
        burstTotal = intent.getIntExtra("count", 200);
        burstSize = Math.max(4, intent.getIntExtra("size", 20));
        burstSent = 0;
        burstCompleted = 0;
        burstBusy = 0;
        burstFailed = 0;
        burstWaiting = false;
        burstFirstMs = now();
        burstLastMs = burstFirstMs;
        pumpBurst();
    }

    private void pumpBurst() {
        while (burstCharacteristic != null && burstSent < burstTotal && !burstWaiting) {
            byte[] value = new byte[burstSize];
            for (int i = 0; i < value.length; i++) {
                value[i] = (byte) burstSent;
            }
            value[0] = (byte) (burstSent >>> 24);
            value[1] = (byte) (burstSent >>> 16);
            value[2] = (byte) (burstSent >>> 8);
            value[3] = (byte) burstSent;
            int result = gatt.writeCharacteristic(burstCharacteristic, value,
                    BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE);
            if (result == BluetoothStatusCodes.SUCCESS) {
                burstSent++;
                burstWaiting = true;
            } else if (result == BluetoothStatusCodes.ERROR_GATT_WRITE_REQUEST_BUSY) {
                burstBusy++;
                handler.postDelayed(this::pumpBurst, BUSY_RETRY_MS);
                return;
            } else {
                burstFailed++;
                burstCharacteristic = null;
                record("call", "what", "burst", "result", result, "at", burstSent);
                return;
            }
        }
    }

    private void rfcomm(String address) {
        if (adapter == null) {
            call("rfcomm", -1);
            return;
        }
        BluetoothDevice device = adapter.getRemoteDevice(address);
        new Thread(() -> {
            String outcome;
            try (BluetoothSocket socket = device.createInsecureRfcommSocketToServiceRecord(RFCOMM_SERVICE)) {
                socket.connect();
                outcome = "connected";
            } catch (IOException | RuntimeException problem) {
                outcome = problem.getClass().getSimpleName();
            }
            String result = outcome;
            handler.post(() -> record("rfcomm", "address", address, "outcome", result));
        }).start();
    }

    // ---- The state file.

    private JSONObject adapterState() throws JSONException {
        PackageManager packages = getPackageManager();
        JSONObject state = new JSONObject();
        state.put("manager", managerPresent);
        state.put("present", adapter != null);
        state.put("featureBluetooth", packages.hasSystemFeature(PackageManager.FEATURE_BLUETOOTH));
        state.put("featureBluetoothLe", packages.hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE));
        if (adapter != null) {
            try {
                state.put("state", adapter.getState());
                state.put("enabled", adapter.isEnabled());
                state.put("scanner", adapter.getBluetoothLeScanner() != null);
                state.put("advertiser", adapter.getBluetoothLeAdvertiser() != null);
                state.put("multipleAdvertisement", adapter.isMultipleAdvertisementSupported());
                state.put("offloadedFiltering", adapter.isOffloadedFilteringSupported());
                state.put("bonded", adapter.getBondedDevices().size());
            } catch (RuntimeException problem) {
                // A missing permission or a stack that is going away must not keep the rest of the state back.
                state.put("error", String.valueOf(problem));
            }
        }
        return state;
    }

    private JSONObject gattState() throws JSONException {
        JSONObject state = new JSONObject();
        state.put("connectionState", connectionState);
        state.put("mtu", mtu);
        JSONArray services = new JSONArray();
        if (gatt != null) {
            for (BluetoothGattService service : gatt.getServices()) {
                JSONObject item = new JSONObject();
                item.put("uuid", service.getUuid().toString());
                item.put("instance", service.getInstanceId());
                item.put("type", service.getType());
                JSONArray characteristics = new JSONArray();
                for (BluetoothGattCharacteristic characteristic : service.getCharacteristics()) {
                    JSONObject entry = new JSONObject();
                    entry.put("uuid", characteristic.getUuid().toString());
                    entry.put("instance", characteristic.getInstanceId());
                    entry.put("properties", characteristic.getProperties());
                    entry.put("permissions", characteristic.getPermissions());
                    JSONArray descriptors = new JSONArray();
                    for (BluetoothGattDescriptor descriptor : characteristic.getDescriptors()) {
                        descriptors.put(descriptor.getUuid().toString());
                    }
                    entry.put("descriptors", descriptors);
                    characteristics.put(entry);
                }
                item.put("characteristics", characteristics);
                services.put(item);
            }
        }
        state.put("services", services);
        return state;
    }

    private void writeState(String nonce) throws JSONException, IOException {
        JSONObject state = new JSONObject();
        state.put("nonce", nonce);
        state.put("now", now());
        state.put("failure", failure);
        state.put("adapter", adapterState());
        JSONObject scan = new JSONObject();
        scan.put("running", scanning);
        scan.put("results", scanResults);
        scan.put("firstMs", scanFirstMs);
        scan.put("lastMs", scanLastMs);
        scan.put("failures", new JSONArray(scanFailures));
        state.put("scan", scan);
        state.put("peers", new JSONArray(peers.values()));
        JSONObject discovery = new JSONObject();
        discovery.put("running", discovering);
        discovery.put("started", discoveriesStarted);
        discovery.put("finished", discoveriesFinished);
        discovery.put("startedMs", discoveryStartedMs);
        discovery.put("finishedMs", discoveryFinishedMs);
        discovery.put("found", new JSONArray(found.values()));
        state.put("discovery", discovery);
        state.put("gatt", gattState());
        JSONObject burst = new JSONObject();
        burst.put("total", burstTotal);
        burst.put("sent", burstSent);
        burst.put("completed", burstCompleted);
        burst.put("busy", burstBusy);
        burst.put("failed", burstFailed);
        burst.put("firstMs", burstFirstMs);
        burst.put("lastMs", burstLastMs);
        state.put("burst", burst);
        state.put("events", new JSONArray(events));
        // A reader never sees half a file: the state is written under another name and renamed.
        File temporary = new File(getFilesDir(), "state.tmp");
        try (FileOutputStream out = new FileOutputStream(temporary)) {
            out.write(state.toString().getBytes(StandardCharsets.UTF_8));
        }
        if (!temporary.renameTo(new File(getFilesDir(), "state.json"))) {
            throw new IOException("state.json was not replaced");
        }
    }
}
