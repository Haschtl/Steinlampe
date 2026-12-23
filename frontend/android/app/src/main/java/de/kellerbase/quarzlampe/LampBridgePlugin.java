package de.kellerbase.quarzlampe;

import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.nfc.NdefMessage;
import android.nfc.NdefRecord;
import android.nfc.NfcAdapter;
import android.nfc.Tag;
import android.nfc.tech.Ndef;
import android.nfc.tech.NdefFormatable;
import android.os.Build;
import android.provider.Settings;
import android.util.Base64;
import com.getcapacitor.JSArray;
import com.getcapacitor.JSObject;
import com.getcapacitor.Plugin;
import com.getcapacitor.PluginCall;
import com.getcapacitor.PluginMethod;
import com.getcapacitor.annotation.CapacitorPlugin;
import de.kellerbase.quarzlampe.lamp.LampCommands;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import de.kellerbase.quarzlampe.lamp.LampUi;
import de.kellerbase.quarzlampe.notify.NotifyListener;
import de.kellerbase.quarzlampe.wake.WakeScheduler;
import java.io.ByteArrayOutputStream;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Iterator;
import java.util.List;
import org.json.JSONObject;

/**
 * The web UI's side of the app's Android features: reads and writes the per-lamp settings
 * (LampConfig), reports and requests the permissions they need, lists apps for the
 * notification choice, and writes NFC tags.
 */
@CapacitorPlugin(name = "LampBridge")
public class LampBridgePlugin extends Plugin {

    private PluginCall nfcCall;
    private String nfcUri;

    // ---- lamps and settings ----

    @PluginMethod
    public void getConfig(PluginCall call) {
        try {
            JSObject ret = new JSObject();
            ret.put("config", JSObject.fromJSONObject(LampConfig.load(getContext())));
            call.resolve(ret);
        } catch (Exception e) {
            call.reject(e.getMessage());
        }
    }

    @PluginMethod
    public void setConfig(PluginCall call) {
        JSObject cfg = call.getObject("config");
        if (cfg == null) {
            call.reject("config missing");
            return;
        }
        LampConfig.replaceSettings(getContext(), cfg);
        afterChange();
        call.resolve();
    }

    @PluginMethod
    public void rememberLamp(PluginCall call) {
        String id = call.getString("id");
        if (id == null) {
            call.reject("id missing");
            return;
        }
        LampConfig.rememberLamp(getContext(), id, call.getString("name"));
        afterChange();
        call.resolve();
    }

    /** The user's own names for the lamps, as the app shows them. */
    @PluginMethod
    public void setLampNames(PluginCall call) {
        JSObject names = call.getObject("names");
        if (names == null) {
            call.resolve();
            return;
        }
        LampConfig.edit(getContext(), (c) -> {
            JSONObject lamps = c.getJSONObject("lamps");
            Iterator<String> it = names.keys();
            while (it.hasNext()) {
                String id = it.next();
                JSONObject lamp = lamps.optJSONObject(id);
                String name = names.optString(id, "");
                if (lamp != null && !name.isEmpty()) lamp.put("name", name);
            }
        });
        afterChange();
        call.resolve();
    }

    @PluginMethod
    public void forgetLamp(PluginCall call) {
        String id = call.getString("id");
        if (id != null) LampConfig.forgetLamp(getContext(), id);
        afterChange();
        call.resolve();
    }

    private void afterChange() {
        WakeScheduler.reschedule(getContext());
        LampUi.refreshAll(getContext());
    }

    /** Sends commands through the same path the widgets use - for the "Try it" buttons. */
    @PluginMethod
    public void test(PluginCall call) {
        String id = call.getString("id");
        String cmd = call.getString("command");
        if (id == null || cmd == null) {
            call.reject("id/command missing");
            return;
        }
        LampCommands.run(getContext(), Collections.singletonList(id), LampCommands.split(cmd), (errors) -> {
            if (errors.isEmpty()) call.resolve();
            else call.reject(String.join("\n", errors));
        });
    }

    // ---- notifications ----

    @PluginMethod
    public void notificationAccess(PluginCall call) {
        JSObject ret = new JSObject();
        ret.put("granted", NotifyListener.hasAccess(getContext()));
        call.resolve(ret);
    }

    @PluginMethod
    public void openNotificationAccess(PluginCall call) {
        Intent i = new Intent(Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        getContext().startActivity(i);
        call.resolve();
    }

    /** Apps with a launcher entry, with name and a small icon, for picking which may blink. */
    @PluginMethod
    public void listApps(PluginCall call) {
        new Thread(() -> {
            PackageManager pm = getContext().getPackageManager();
            Intent launcher = new Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER);
            List<ResolveInfo> infos = pm.queryIntentActivities(launcher, 0);
            List<JSObject> apps = new ArrayList<>();
            List<String> seen = new ArrayList<>();
            for (ResolveInfo ri : infos) {
                String pkg = ri.activityInfo.packageName;
                if (seen.contains(pkg) || pkg.equals(getContext().getPackageName())) continue;
                seen.add(pkg);
                JSObject a = new JSObject();
                a.put("pkg", pkg);
                a.put("label", ri.loadLabel(pm).toString());
                a.put("icon", iconDataUrl(ri.loadIcon(pm)));
                apps.add(a);
            }
            Collections.sort(apps, (x, y) -> x.getString("label").compareToIgnoreCase(y.getString("label")));
            JSObject ret = new JSObject();
            ret.put("apps", new JSArray(apps));
            call.resolve(ret);
        }, "list-apps").start();
    }

    private static String iconDataUrl(Drawable d) {
        try {
            int size = 64;
            Bitmap b = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888);
            Canvas c = new Canvas(b);
            d.setBounds(0, 0, size, size);
            d.draw(c);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            b.compress(Bitmap.CompressFormat.PNG, 100, out);
            return "data:image/png;base64," + Base64.encodeToString(out.toByteArray(), Base64.NO_WRAP);
        } catch (Exception e) {
            return "";
        }
    }

    // ---- alarm sync ----

    @PluginMethod
    public void alarmInfo(PluginCall call) {
        JSObject ret = new JSObject();
        long alarm = WakeScheduler.nextAlarm(getContext());
        ret.put("nextAlarm", alarm == 0 ? null : alarm);
        ret.put("exact", WakeScheduler.canExact(getContext()));
        JSObject starts = new JSObject();
        for (String id : LampConfig.ids(getContext())) {
            Long s = WakeScheduler.startFor(getContext(), id);
            if (s != null) starts.put(id, s);
        }
        ret.put("starts", starts);
        call.resolve(ret);
    }

    @PluginMethod
    public void openExactAlarmSettings(PluginCall call) {
        if (Build.VERSION.SDK_INT >= 31) {
            Intent i = new Intent(Settings.ACTION_REQUEST_SCHEDULE_EXACT_ALARM, Uri.parse("package:" + getContext().getPackageName()))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            getContext().startActivity(i);
        }
        call.resolve();
    }

    // ---- NFC ----

    @PluginMethod
    public void nfcStatus(PluginCall call) {
        NfcAdapter nfc = NfcAdapter.getDefaultAdapter(getContext());
        JSObject ret = new JSObject();
        ret.put("available", nfc != null);
        ret.put("enabled", nfc != null && nfc.isEnabled());
        call.resolve(ret);
    }

    @PluginMethod
    public void openNfcSettings(PluginCall call) {
        getContext().startActivity(new Intent(Settings.ACTION_NFC_SETTINGS).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        call.resolve();
    }

    /** Waits for a tag to be held to the phone and writes the command URI onto it. */
    @PluginMethod
    public void writeNfcTag(PluginCall call) {
        String uri = call.getString("uri");
        Activity activity = getActivity();
        NfcAdapter nfc = NfcAdapter.getDefaultAdapter(getContext());
        if (uri == null || !uri.startsWith("quarzlampe://")) {
            call.reject("invalid uri");
            return;
        }
        if (nfc == null || !nfc.isEnabled() || activity == null) {
            call.reject("NFC is off", "NFC_OFF");
            return;
        }
        stopNfc();
        nfcCall = call;
        nfcUri = uri;
        int flags = NfcAdapter.FLAG_READER_NFC_A | NfcAdapter.FLAG_READER_NFC_B | NfcAdapter.FLAG_READER_NFC_F
            | NfcAdapter.FLAG_READER_NFC_V | NfcAdapter.FLAG_READER_SKIP_NDEF_CHECK;
        nfc.enableReaderMode(activity, this::onTag, flags, null);
    }

    @PluginMethod
    public void cancelNfcWrite(PluginCall call) {
        PluginCall pending = nfcCall;
        stopNfc();
        if (pending != null) pending.reject("cancelled", "CANCELLED");
        call.resolve();
    }

    private void onTag(Tag tag) {
        PluginCall call = nfcCall;
        String uri = nfcUri;
        if (call == null) return;
        // The URI says what to do; the application record makes sure this app handles it.
        NdefMessage msg = new NdefMessage(new NdefRecord[] {
            NdefRecord.createUri(uri),
            NdefRecord.createApplicationRecord(getContext().getPackageName()),
        });
        try {
            Ndef ndef = Ndef.get(tag);
            if (ndef != null) {
                ndef.connect();
                try {
                    if (!ndef.isWritable()) throw new Exception(getContext().getString(R.string.nfc_read_only));
                    if (ndef.getMaxSize() < msg.toByteArray().length) throw new Exception(getContext().getString(R.string.nfc_too_small));
                    ndef.writeNdefMessage(msg);
                } finally {
                    ndef.close();
                }
            } else {
                NdefFormatable f = NdefFormatable.get(tag);
                if (f == null) throw new Exception(getContext().getString(R.string.nfc_unsupported));
                f.connect();
                try {
                    f.format(msg);
                } finally {
                    f.close();
                }
            }
            stopNfc();
            call.resolve();
        } catch (Exception e) {
            // Keep waiting: the user can hold another tag (or the same one again).
            JSObject ev = new JSObject();
            ev.put("error", e.getMessage() == null ? e.toString() : e.getMessage());
            notifyListeners("nfcError", ev);
        }
    }

    private void stopNfc() {
        nfcCall = null;
        nfcUri = null;
        Activity activity = getActivity();
        NfcAdapter nfc = NfcAdapter.getDefaultAdapter(getContext());
        if (nfc != null && activity != null) {
            try {
                nfc.disableReaderMode(activity);
            } catch (Exception ignored) {}
        }
    }

    @Override
    protected void handleOnPause() {
        // Reader mode only works in the foreground; Android drops it on pause anyway.
        PluginCall pending = nfcCall;
        stopNfc();
        if (pending != null) pending.reject("cancelled", "CANCELLED");
        super.handleOnPause();
    }
}
