package de.kellerbase.quarzlampe.lamp;

import android.Manifest;
import android.annotation.SuppressLint;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.util.Log;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import de.kellerbase.quarzlampe.R;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.List;
import java.util.UUID;

/**
 * A short native BLE session with one lamp: connect, send command lines, read back the lamp's
 * on/off state and brightness, disconnect. Used by everything that runs while the app is
 * closed (tiles, widgets, notifications, alarm sync, Tasker, NFC).
 *
 * Sessions run one at a time on a private thread: Android's BLE stack copes badly with
 * concurrent connection attempts. The lamp is addressed by its fixed MAC and the phone's
 * existing bond, so no scan is needed. The app's own UI may hold a connection to the same lamp
 * at the same time - Android shares the link between both.
 */
public final class LampLink {

    private static final String TAG = "LampLink";

    static final UUID SERVICE = UUID.fromString("d94d86d7-1eaf-47a4-9d1e-7a90bf34e66b");
    static final UUID CMD = UUID.fromString("4bb5047d-0d8b-4c5e-81cd-6fb5c0d1d1f7");
    static final UUID STATUS = UUID.fromString("c5ad78b6-9b77-4a96-9a42-8e6e9a40c123");
    static final UUID CCCD = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");

    private static final long SESSION_TIMEOUT_MS = 12000;
    /** After the commands: how long to wait for a state line the lamp sends on its own. */
    private static final long STATE_GRACE_MS = 900;
    /** After asking explicitly ("status raw"): how long to wait for the answer. */
    private static final long STATE_ASK_MS = 3500;

    public static final class State {
        public final boolean on;
        public final float bri;

        State(boolean on, float bri) {
            this.on = on;
            this.bri = bri;
        }
    }

    public interface Callback {
        /** error is null on success; state is null if the lamp didn't report it in time. */
        void done(@Nullable String error, @Nullable State state);
    }

    private static final HandlerThread THREAD = new HandlerThread("lamp-link");
    private static final Handler HANDLER;
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final ArrayDeque<Session> QUEUE = new ArrayDeque<>();
    private static Session current;

    static {
        THREAD.start();
        HANDLER = new Handler(THREAD.getLooper());
    }

    private LampLink() {}

    public static void run(Context ctx, String mac, List<String> commands, Callback cb) {
        Session s = new Session(ctx.getApplicationContext(), mac, commands, cb);
        HANDLER.post(() -> {
            QUEUE.add(s);
            next();
        });
    }

    private static void next() {
        if (current != null || QUEUE.isEmpty()) return;
        current = QUEUE.poll();
        current.start();
    }

    @Nullable
    static State parseState(String line) {
        if (!line.startsWith("STATE|") && !line.startsWith("STATUS|")) return null;
        Boolean on = null;
        float bri = -1;
        for (String part : line.split("\\|")) {
            int eq = part.indexOf('=');
            if (eq <= 0) continue;
            String k = part.substring(0, eq);
            String v = part.substring(eq + 1).trim();
            if (k.equals("lamp")) on = v.equalsIgnoreCase("ON") || v.equals("1");
            else if (k.equals("bri")) {
                try {
                    bri = Float.parseFloat(v.replace("%", ""));
                } catch (NumberFormatException ignored) {}
            }
        }
        return on == null || bri < 0 ? null : new State(on, bri);
    }

    @SuppressLint("MissingPermission") // checked in start()
    private static final class Session extends BluetoothGattCallback {
        final Context ctx;
        final String mac;
        final List<String> commands;
        final Callback cb;
        BluetoothGatt gatt;
        BluetoothGattCharacteristic cmdChar;
        BluetoothGattCharacteristic statusChar;
        int nextCmd = 0;
        boolean commandsDone = false;
        boolean askedState = false;
        boolean finished = false;
        boolean retried = false;
        State state;
        final StringBuilder rx = new StringBuilder();
        final Runnable timeout = this::onTimeout;
        final Runnable stateWait = this::onStateWaitOver;

        Session(Context ctx, String mac, List<String> commands, Callback cb) {
            this.ctx = ctx;
            this.mac = mac;
            this.commands = commands;
            this.cb = cb;
        }

        void onTimeout() {
            finish(ctx.getString(R.string.err_timeout));
        }

        void start() {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S
                && ctx.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED) {
                finish(ctx.getString(R.string.err_permission));
                return;
            }
            BluetoothManager bm = (BluetoothManager) ctx.getSystemService(Context.BLUETOOTH_SERVICE);
            BluetoothAdapter adapter = bm == null ? null : bm.getAdapter();
            if (adapter == null || !adapter.isEnabled()) {
                finish(ctx.getString(R.string.err_bt_off));
                return;
            }
            if (!BluetoothAdapter.checkBluetoothAddress(mac)) {
                finish(ctx.getString(R.string.err_unknown_lamp));
                return;
            }
            HANDLER.postDelayed(timeout, SESSION_TIMEOUT_MS);
            connect(adapter.getRemoteDevice(mac));
        }

        void connect(BluetoothDevice device) {
            gatt = device.connectGatt(ctx, false, this, BluetoothDevice.TRANSPORT_LE, BluetoothDevice.PHY_LE_1M_MASK, HANDLER);
            if (gatt == null) finish(ctx.getString(R.string.err_connect, 0));
        }

        @Override
        public void onConnectionStateChange(BluetoothGatt g, int status, int newState) {
            if (finished || g != gatt) return;
            if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                // Bigger packets: the lamp's status lines arrive in far fewer pieces.
                if (!g.requestMtu(247)) g.discoverServices();
                return;
            }
            // 133 (GATT_ERROR) is Android's catch-all for a connection attempt that didn't take;
            // a second attempt usually does.
            if (!retried && !commandsDone) {
                retried = true;
                BluetoothDevice d = g.getDevice();
                g.close();
                gatt = null;
                HANDLER.postDelayed(() -> {
                    if (!finished) connect(d);
                }, 400);
                return;
            }
            finish(ctx.getString(R.string.err_connect, status));
        }

        @Override
        public void onMtuChanged(BluetoothGatt g, int mtu, int status) {
            if (!finished) g.discoverServices();
        }

        @Override
        public void onServicesDiscovered(BluetoothGatt g, int status) {
            if (finished) return;
            BluetoothGattService svc = g.getService(SERVICE);
            if (status != BluetoothGatt.GATT_SUCCESS || svc == null) {
                finish(ctx.getString(R.string.err_not_a_lamp));
                return;
            }
            cmdChar = svc.getCharacteristic(CMD);
            statusChar = svc.getCharacteristic(STATUS);
            if (cmdChar == null) {
                finish(ctx.getString(R.string.err_not_a_lamp));
                return;
            }
            if (statusChar != null && subscribe()) return; // continues in onDescriptorWrite
            writeNext();
        }

        boolean subscribe() {
            BluetoothGattDescriptor d = statusChar.getDescriptor(CCCD);
            if (d == null || !gatt.setCharacteristicNotification(statusChar, true)) return false;
            boolean indicate = (statusChar.getProperties() & BluetoothGattCharacteristic.PROPERTY_INDICATE) != 0;
            byte[] v = indicate ? BluetoothGattDescriptor.ENABLE_INDICATION_VALUE : BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE;
            if (Build.VERSION.SDK_INT >= 33) return gatt.writeDescriptor(d, v) == BluetoothGatt.GATT_SUCCESS;
            d.setValue(v);
            return gatt.writeDescriptor(d);
        }

        @Override
        public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor d, int status) {
            // Without the subscription the commands still work; only the state stays unknown.
            if (!finished) writeNext();
        }

        void writeNext() {
            if (finished) return;
            if (nextCmd >= commands.size()) {
                commandsDone = true;
                if (state != null) finish(null);
                else HANDLER.postDelayed(stateWait, STATE_GRACE_MS);
                return;
            }
            String line = commands.get(nextCmd++);
            state = null; // a state line from before this command is outdated
            if (!write(line)) finish(ctx.getString(R.string.err_send));
        }

        boolean write(String line) {
            byte[] bytes = (line.endsWith("\n") ? line : line + "\n").getBytes(StandardCharsets.UTF_8);
            int type = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT; // with response: nothing lost
            if (Build.VERSION.SDK_INT >= 33) return gatt.writeCharacteristic(cmdChar, bytes, type) == BluetoothGatt.GATT_SUCCESS;
            cmdChar.setWriteType(type);
            cmdChar.setValue(bytes);
            return gatt.writeCharacteristic(cmdChar);
        }

        @Override
        public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
            if (finished) return;
            if (status != BluetoothGatt.GATT_SUCCESS) {
                finish(ctx.getString(R.string.err_rejected, status));
                return;
            }
            if (askedState) return;
            writeNext();
        }

        void onStateWaitOver() {
            if (finished) return;
            if (state != null || askedState || statusChar == null) {
                finish(null);
                return;
            }
            askedState = true;
            if (!write("status raw")) finish(null);
            else HANDLER.postDelayed(stateWait, STATE_ASK_MS);
        }

        @Override
        public void onCharacteristicChanged(@NonNull BluetoothGatt g, @NonNull BluetoothGattCharacteristic c, @NonNull byte[] value) {
            onData(value);
        }

        @Override
        @SuppressWarnings("deprecation")
        public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c) {
            if (Build.VERSION.SDK_INT < 33) onData(c.getValue());
        }

        void onData(byte[] value) {
            if (finished || value == null) return;
            rx.append(new String(value, StandardCharsets.UTF_8));
            int nl;
            while ((nl = rx.indexOf("\n")) >= 0) {
                String line = rx.substring(0, nl).trim();
                rx.delete(0, nl + 1);
                State s = parseState(line);
                if (s != null) {
                    state = s;
                    // Only a state reported after our commands reflects them.
                    if (commandsDone) finish(null);
                }
            }
        }

        void finish(@Nullable String error) {
            if (finished) return;
            finished = true;
            HANDLER.removeCallbacks(timeout);
            HANDLER.removeCallbacks(stateWait);
            if (gatt != null) {
                try {
                    gatt.disconnect();
                    gatt.close();
                } catch (Exception ignored) {}
                gatt = null;
            }
            if (error != null) Log.w(TAG, mac + ": " + error);
            final State s = error == null ? state : null;
            MAIN.post(() -> cb.done(error, s));
            current = null;
            next();
        }
    }
}
