package cn.pocket.shan;

import android.annotation.SuppressLint;
import android.bluetooth.*;
import android.bluetooth.le.*;
import android.content.Context;
import android.os.*;

import java.util.*;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;

/**
 * UI thread owns the queue. A late callback from a previous GATT can never finish a new request.
 */
@SuppressLint("MissingPermission")
@SuppressWarnings("deprecation")
final class Link {
    interface Listener {
        void found(BluetoothDevice dev, int rssi);

        void connection(String title, boolean online);

        void receive(int id, byte[] value);

        void error(String text);
    }

    private final Handler main = new Handler(Looper.getMainLooper());
    private final Context context;
    private final Listener listener;
    private final BluetoothAdapter adapter;
    private BluetoothGatt gatt;
    private BluetoothGattService service;
    private BluetoothDevice target;
    private ScanCallback scan;
    private BluetoothLeScanner scanner;
    private static final UUID CCC = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");
    private final ArrayDeque<Job> jobs = new ArrayDeque<>();
    private Job active;
    private int retries;
    private boolean online;
    private byte[] earlyCapture;
    private final Runnable reconnect =
            () -> {
                if (target != null) open();
            };
    private final Runnable timeout = () -> lost("通信超时");
    private final Runnable scanEnd = this::scanEnded;

    private void scanEnded() {
        stopScan();
        listener.connection("未连接", false);
    }

    private static final class Job {
        final int id;
        final byte[] data;
        final boolean notify;
        final Consumer<byte[]> done;
        final BooleanSupplier valid;

        Job(int id, byte[] data, boolean notify, Consumer<byte[]> done) {
            this(id, data, notify, done, () -> true);
        }

        Job(int id, byte[] data, boolean notify, Consumer<byte[]> done, BooleanSupplier valid) {
            this.id = id;
            this.data = data;
            this.notify = notify;
            this.done = done;
            this.valid = valid;
        }
    }

    Link(Context context, Listener listener) {
        this.context = context;
        this.listener = listener;
        BluetoothManager manager = context.getSystemService(BluetoothManager.class);
        this.adapter = manager == null ? null : manager.getAdapter();
    }

    boolean enabled() {
        return adapter != null && adapter.isEnabled();
    }

    boolean scanning() {
        return scan != null;
    }

    boolean online() {
        return online;
    }

    String deviceId() {
        return target.getAddress().replace(":", "");
    }

    void scan() {
        stopScan();
        if (target != null) close();
        try {
            scanner = adapter.getBluetoothLeScanner();
            if (scanner == null) throw new IllegalStateException();
            scan =
                    new ScanCallback() {
                        @Override
                        public void onScanResult(int type, ScanResult result) {
                            main.post(
                                    () -> {
                                        if (scan == this)
                                            listener.found(result.getDevice(), result.getRssi());
                                    });
                        }

                        @Override
                        public void onScanFailed(int code) {
                            main.post(
                                    () -> {
                                        if (scan != this) return;
                                        scanEnd.run();
                                        listener.error("蓝牙扫描失败，稍后重试 · " + code);
                                    });
                        }
                    };
            List<ScanFilter> filters =
                    Arrays.asList(
                            new ScanFilter.Builder().setDeviceName("Zhihu-S3").build(),
                            new ScanFilter.Builder()
                                    .setServiceUuid(new ParcelUuid(Protocol.uuid(0)))
                                    .build());
            scanner.startScan(
                    filters,
                    new ScanSettings.Builder()
                            .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                            .build(),
                    scan);
            listener.connection("搜索中", false);
            main.postDelayed(scanEnd, 12000);
        } catch (RuntimeException e) {
            scanEnd.run();
            listener.error("请开启蓝牙和附近设备权限后重试");
        }
    }

    void stopScan() {
        main.removeCallbacks(scanEnd);
        if (scan != null)
            try {
                scanner.stopScan(scan);
            } catch (RuntimeException ignored) {
            }
        scan = null;
        scanner = null;
    }

    void connect(BluetoothDevice dev) {
        close();
        target = dev;
        open();
    }

    private void open() {
        try {
            listener.connection(retries == 0 ? "连接中" : "重连中", false);
            gatt = target.connectGatt(context, false, callback, BluetoothDevice.TRANSPORT_LE);
            if (gatt == null) throw new IllegalStateException();
            timer();
        } catch (RuntimeException e) {
            lost("无法连接");
        }
    }

    private void timer() {
        main.removeCallbacks(timeout);
        main.postDelayed(timeout, 14000);
    }

    private void release() {
        main.removeCallbacks(timeout);
        main.removeCallbacks(reconnect);
        jobs.clear();
        active = null;
        online = false;
        earlyCapture = null;
        service = null;
        BluetoothGatt old = gatt;
        gatt = null;
        if (old != null)
            try {
                old.disconnect();
                old.close();
            } catch (RuntimeException ignored) {
            }
    }

    void close() {
        target = null;
        stopScan();
        release();
        retries = 0;
        listener.connection("未连接", false);
    }

    private void lost(String msg) {
        release();
        if (target != null && retries < 3) {
            listener.connection("重连中", false);
            main.postDelayed(reconnect, 1200L << retries++);
        } else {
            close();
            listener.error(msg + "，请确认设备已开机且未被其他页面占用");
        }
    }

    private void discover() {
        timer();
        if (!gatt.discoverServices()) lost("无法读取蓝牙服务");
    }

    private void setup() {
        main.removeCallbacks(timeout);
        service = gatt.getService(Protocol.uuid(0));
        if (service == null || ch(1) == null || ch(0x10) == null || ch(3) == null) {
            close();
            listener.error("未发现口袋山 V12 服务，请核对固件");
            return;
        }
        subscribe(0x10);
        subscribe(3);
        boolean audio = ch(0x13) != null && ch(6) != null;
        if (audio) subscribe(0x13);
        read(
                0x10,
                v -> {
                    if (v == null || Protocol.State.decode(v) == null) {
                        lost("无法读取设备状态");
                        return;
                    }
                    retries = 0;
                    online = true;
                    // Queue live audio before listeners enqueue settings reads or other commands.
                    // A missing or rejected live subscription must not disable stored clips.
                    if (audio && ch(Recorder.LIVE) != null) subscribe(Recorder.LIVE);
                    if (audio) readAudioStatus(2);
                    for (int id : new int[] {DeviceSettings.LIGHT, DeviceSettings.PALETTE,
                            DeviceSettings.ACTIVE_GUIDE}) {
                        // Older firmware lacks settings. Readback still works without CCC.
                        if (ch(id) != null) enqueue(new Job(id, null, true, ignored -> {}));
                    }
                    listener.connection("已连接", true);
                    listener.receive(0x10, v);
                    if (earlyCapture != null) {
                        listener.receive(0x13, earlyCapture);
                        earlyCapture = null;
                    }
                    readSetting(DeviceSettings.ACTIVE_GUIDE);
                });
    }

    private BluetoothGattCharacteristic ch(int id) {
        return service.getCharacteristic(Protocol.uuid(id));
    }

    boolean supports(int id) {
        return online && ch(id) != null;
    }

    void readSetting(int id) {
        if (supports(id))
            read(id, value -> listener.receive(id, value == null ? new byte[0] : value));
    }

    private void subscribe(int id) {
        enqueue(
                new Job(
                        id,
                        null,
                        true,
                        v -> {
                            if (v == null && id == Recorder.LIVE)
                                listener.error("未能同步录音流，结束录音后将自动接收");
                            else if (v == null && id == 0x13)
                                listener.error("未能订阅录音状态，将主动读取");
                            else if (v == null) lost("无法订阅设备状态");
                        }));
    }

    void command(byte[] cmd) {
        command(
                cmd,
                () -> true,
                ok -> {
                    if (!ok) listener.error("设备未接受指令");
                });
    }

    void command(byte[] cmd, BooleanSupplier valid, Consumer<Boolean> done) {
        if (!online) {
            done.accept(false);
            return;
        }
        enqueue(new Job(1, cmd, false, v -> done.accept(v != null), valid));
    }

    void refreshStatus() {
        if (!online) return;
        read(
                0x10,
                v -> {
                    if (v != null) listener.receive(0x10, v);
                });
        if (ch(0x13) != null && ch(6) != null) readAudioStatus(2);
    }

    private void readAudioStatus(int retriesLeft) {
        read(0x13, v -> {
            if (v != null && Protocol.Status.decode(v) != null) listener.receive(0x13, v);
            else if (retriesLeft > 0) readAudioStatus(retriesLeft - 1);
            else listener.error("暂时无法读取录音状态，请重新连接设备");
        });
    }

    private void read(int id, Consumer<byte[]> done) {
        enqueue(new Job(id, null, false, done));
    }

    private void write(int id, byte[] value, Consumer<byte[]> done) {
        enqueue(new Job(id, value, false, done));
    }

    void exchange(byte[] query, Consumer<byte[]> reply) {
        if (!online) {
            reply.accept(null);
            return;
        }
        write(
                6,
                query,
                ok -> {
                    // Keep each query and its reply together. Controls can run between blocks.
                    if (ok != null) jobs.addFirst(new Job(6, null, false, reply));
                    else reply.accept(null);
                });
    }

    private void enqueue(Job j) {
        jobs.add(j);
        pump();
    }

    private void pump() {
        if (gatt == null || active != null) return;
        // A physical button event can supersede a command waiting behind a GATT read.
        while (!jobs.isEmpty() && !jobs.peek().valid.getAsBoolean()) jobs.remove();
        if (jobs.isEmpty()) return;
        Job j = active = jobs.remove();
        BluetoothGattCharacteristic c = ch(j.id);
        boolean started = false;
        try {
            if (j.notify) {
                BluetoothGattDescriptor d = c.getDescriptor(CCC);
                if (d != null && gatt.setCharacteristicNotification(c, true)) {
                    d.setValue(BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE);
                    started = gatt.writeDescriptor(d);
                }
            } else if (j.data != null) {
                c.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
                c.setValue(j.data);
                started = gatt.writeCharacteristic(c);
            } else started = gatt.readCharacteristic(c);
        } catch (RuntimeException ignored) {
        }
        if (started) timer();
        else
            main.post(
                    () -> {
                        if (active == j) finish(j.id, null);
                    });
    }

    private void finish(int id, byte[] value) {
        if (active == null || active.id != id) return;
        main.removeCallbacks(timeout);
        Job job = active;
        active = null;
        job.done.accept(value);
        pump();
    }

    private int id(BluetoothGattCharacteristic c) {
        return (int) (c.getUuid().getLeastSignificantBits() & 65535);
    }

    private void run(BluetoothGatt g, Runnable action) {
        main.post(
                () -> {
                    if (gatt == g)
                        try {
                            action.run();
                        } catch (SecurityException ex) {
                            close();
                            listener.error("请重新授权附近设备");
                        }
                });
    }

    private final BluetoothGattCallback callback =
            new BluetoothGattCallback() {
                @Override
                public void onConnectionStateChange(BluetoothGatt g, int status, int state) {
                    run(
                            g,
                            () -> {
                                if (status != 0 || state == BluetoothProfile.STATE_DISCONNECTED) {
                                    lost("设备已断开");
                                    return;
                                }
                                if (state == BluetoothProfile.STATE_CONNECTED) {
                                    timer();
                                    if (!g.requestMtu(517)) discover();
                                }
                            });
                }

                @Override
                public void onMtuChanged(BluetoothGatt g, int mtu, int status) {
                    run(
                            g,
                            () -> {
                                if (service == null) discover();
                            });
                }

                @Override
                public void onServicesDiscovered(BluetoothGatt g, int status) {
                    run(
                            g,
                            () -> {
                                if (status == 0) setup();
                                else lost("蓝牙服务异常");
                            });
                }

                @Override
                public void onDescriptorWrite(
                        BluetoothGatt g, BluetoothGattDescriptor d, int status) {
                    run(
                            g,
                            () ->
                                    finish(
                                            id(d.getCharacteristic()),
                                            status == 0 ? new byte[0] : null));
                }

                @Override
                public void onCharacteristicWrite(
                        BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
                    run(g, () -> finish(id(c), status == 0 ? new byte[0] : null));
                }

                @Override
                public void onCharacteristicRead(
                        BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
                    byte[] value = c.getValue();
                    onCharacteristicRead(g, c, value == null ? new byte[0] : value.clone(), status);
                }

                @Override
                public void onCharacteristicRead(
                        BluetoothGatt g, BluetoothGattCharacteristic c, byte[] value, int status) {
                    run(g, () -> finish(id(c), status == 0 ? value : null));
                }

                @Override
                public void onCharacteristicChanged(
                        BluetoothGatt g, BluetoothGattCharacteristic c) {
                    byte[] v = c.getValue();
                    if (v != null) onCharacteristicChanged(g, c, v.clone());
                }

                @Override
                public void onCharacteristicChanged(
                        BluetoothGatt g, BluetoothGattCharacteristic c, byte[] v) {
                    run(
                            g,
                            () -> {
                                if (online) listener.receive(id(c), v);
                                else if (id(c) == 0x13) {
                                    // A short physical recording may begin and end before the
                                    // initial 0010 read completes. Preserve its original baseline.
                                    Protocol.Status audio = Protocol.Status.decode(v);
                                    if (audio != null && (audio.recording || audio.stopping))
                                        earlyCapture = v.clone();
                                }
                            });
                }
            };
}
