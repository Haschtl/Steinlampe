package de.kellerbase.quarzlampe.notify;

import android.content.Context;
import android.content.SharedPreferences;
import android.media.AudioManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import de.kellerbase.quarzlampe.lamp.LampCommands;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Set;
import java.util.concurrent.Executor;
import org.json.JSONObject;

/**
 * On-Air: lamps with "onAir" enabled are switched on while a call is running - a phone call
 * or a call in WhatsApp, Signal, Teams, Zoom & co. - and off again once it has ended.
 *
 * A call is recognised by the phone's audio mode (in call / in communication), which every
 * calling app sets. Watched from NotifyListener, the one part of the app Android keeps
 * running in the background: through a mode listener (Android 12+), on call notifications,
 * and by a slow check while a call is on.
 */
public final class OnAir {

    private OnAir() {}

    private static final String TAG = "OnAir";
    /** A call must last this long before the lamp goes on - skips brief mode flickers. */
    private static final long ON_DEBOUNCE_MS = 2000;
    /** ...and be over this long before it goes off - apps switch modes when a call hands over. */
    private static final long OFF_DEBOUNCE_MS = 4000;
    /** While a call is on (or a lamp still lit): check again this often, in case an event is missed. */
    private static final long POLL_MS = 15000;
    private static final String PREFS = "on_air";
    private static final String KEY_LIT = "lit";

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static Context app;
    private static Boolean observed;
    private static long observedSince;
    private static boolean busy;
    /** Attempts to switch lamps on during the current call; a lamp out of reach isn't chased all call long. */
    private static final int MAX_ON_ATTEMPTS = 3;
    private static int onAttempts;
    private static Object modeListener;

    public static boolean inCall(Context ctx) {
        AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am == null) return false;
        int m = am.getMode();
        // 5/6: MODE_CALL_REDIRECT / MODE_COMMUNICATION_REDIRECT (Android 13) - call moved to another device.
        return m == AudioManager.MODE_IN_CALL || m == AudioManager.MODE_IN_COMMUNICATION || m == 5 || m == 6;
    }

    /** NotifyListener is connected: start watching. */
    public static void start(Context ctx) {
        app = ctx.getApplicationContext();
        if (Build.VERSION.SDK_INT >= 31 && modeListener == null) {
            AudioManager am = (AudioManager) app.getSystemService(Context.AUDIO_SERVICE);
            Executor ex = MAIN::post;
            AudioManager.OnModeChangedListener l = (mode) -> check(app);
            am.addOnModeChangedListener(ex, l);
            modeListener = l;
        }
        check(app);
    }

    public static void stop() {
        if (Build.VERSION.SDK_INT >= 31 && modeListener != null && app != null) {
            AudioManager am = (AudioManager) app.getSystemService(Context.AUDIO_SERVICE);
            am.removeOnModeChangedListener((AudioManager.OnModeChangedListener) modeListener);
        }
        modeListener = null;
    }

    private static final Runnable RECHECK = () -> { if (app != null) check(app); };

    /** Looks at the call state now; switches lamps once it has settled. Main thread. */
    public static void check(Context ctx) {
        if (Looper.myLooper() != Looper.getMainLooper()) {
            MAIN.post(() -> check(ctx));
            return;
        }
        app = ctx.getApplicationContext();
        MAIN.removeCallbacks(RECHECK);
        boolean call = inCall(app);
        long now = System.currentTimeMillis();
        if (observed == null || observed != call) {
            observed = call;
            observedSince = now;
            onAttempts = 0;
        }
        long settle = call ? ON_DEBOUNCE_MS : OFF_DEBOUNCE_MS;
        long left = observedSince + settle - now;
        if (left > 0) {
            MAIN.postDelayed(RECHECK, left + 50);
            return;
        }
        apply(call);
        if (call || !lit(app).isEmpty()) MAIN.postDelayed(RECHECK, POLL_MS);
    }

    private static void apply(boolean call) {
        if (busy) return; // the running session calls check() again when done
        Set<String> lit = lit(app);
        List<String> toSwitch = new ArrayList<>();
        if (call) {
            for (String id : enabledLamps(app)) if (!lit.contains(id)) toSwitch.add(id);
        } else {
            toSwitch.addAll(lit); // also lamps whose On-Air was switched off during the call
        }
        if (toSwitch.isEmpty()) return;
        if (call && onAttempts++ >= MAX_ON_ATTEMPTS) return;
        busy = true;
        Log.i(TAG, (call ? "call started, on: " : "call ended, off: ") + toSwitch);
        List<String> ok = new ArrayList<>();
        runEach(toSwitch, 0, call ? "on" : "off", ok, () -> {
            Set<String> now = lit(app);
            if (call) now.addAll(ok);
            else now.removeAll(ok);
            setLit(app, now);
            busy = false;
            // The call may have ended (or started) meanwhile; lamps that failed get another try.
            MAIN.removeCallbacks(RECHECK);
            MAIN.postDelayed(RECHECK, ok.size() == toSwitch.size() ? 0 : POLL_MS);
        });
    }

    /** One lamp at a time, so each one's success is known. */
    private static void runEach(List<String> ids, int i, String cmd, List<String> ok, Runnable done) {
        if (i >= ids.size()) {
            done.run();
            return;
        }
        String id = ids.get(i);
        LampCommands.run(app, Collections.singletonList(id), Collections.singletonList(cmd), (errors) -> {
            if (errors.isEmpty()) ok.add(id);
            else Log.w(TAG, errors.toString());
            runEach(ids, i + 1, cmd, ok, done);
        });
    }

    private static List<String> enabledLamps(Context ctx) {
        List<String> out = new ArrayList<>();
        JSONObject lamps = LampConfig.load(ctx).optJSONObject("lamps");
        Iterator<String> it = lamps.keys();
        while (it.hasNext()) {
            String id = it.next();
            JSONObject l = lamps.optJSONObject(id);
            if (l != null && l.optBoolean("onAir", false)) out.add(id);
        }
        return out;
    }

    /** Lamps On-Air has switched on - kept on disk so they still go off after a restart. */
    private static Set<String> lit(Context ctx) {
        return new HashSet<>(prefs(ctx).getStringSet(KEY_LIT, Collections.emptySet()));
    }

    private static void setLit(Context ctx, Set<String> ids) {
        prefs(ctx).edit().putStringSet(KEY_LIT, new HashSet<>(ids)).apply();
    }

    private static SharedPreferences prefs(Context ctx) {
        return ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }
}
