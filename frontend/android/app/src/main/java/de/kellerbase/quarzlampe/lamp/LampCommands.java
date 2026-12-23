package de.kellerbase.quarzlampe.lamp;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.widget.Toast;
import androidx.annotation.Nullable;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;
import org.json.JSONObject;

/**
 * Runs commands on one or more lamps (one after the other) and keeps everything that shows
 * a lamp's state - widgets, quick settings tiles - up to date afterwards.
 */
public final class LampCommands {

    private LampCommands() {}

    public interface Done {
        void done(List<String> errors);
    }

    /**
     * Commands other apps and NFC tags may send. Deliberately leaves out anything that
     * changes the lamp's setup (factory reset, firmware update, trust list, configuration):
     * those stay in the app.
     */
    private static final String[] EXTERNAL_ALLOWED = {
        "on", "off", "toggle", "bri", "mode", "next", "prev", "profile load", "notify", "wake",
        "sleep", "sos", "morse", "auto", "ramp", "demo", "idleoff", "music", "clap", "light",
    };

    public static boolean allowedExternally(String cmd) {
        String c = cmd.trim().toLowerCase(Locale.ROOT);
        for (String a : EXTERNAL_ALLOWED) {
            if (c.equals(a) || c.startsWith(a + " ")) return true;
        }
        return false;
    }

    /** "bri +10" / "bri -10": relative to the lamp's last known brightness. */
    static String resolveRelative(Context ctx, String id, String cmd) {
        String c = cmd.trim();
        if (!c.matches("(?i)bri [+-]\\d+(\\.\\d+)?")) return c;
        float delta = Float.parseFloat(c.substring(4).trim());
        float cur = 50;
        JSONObject lamp = LampConfig.lamp(ctx, id);
        JSONObject st = lamp == null ? null : lamp.optJSONObject("state");
        if (st != null) cur = (float) st.optDouble("bri", 50);
        float v = Math.max(1, Math.min(100, cur + delta));
        return "bri " + Math.round(v);
    }

    public static void run(Context ctx, List<String> lampIds, List<String> commands, @Nullable Done done) {
        Context app = ctx.getApplicationContext();
        List<String> errors = new ArrayList<>();
        runFrom(app, lampIds, 0, commands, errors, done);
    }

    private static void runFrom(Context ctx, List<String> ids, int i, List<String> commands, List<String> errors, @Nullable Done done) {
        if (i >= ids.size()) {
            LampUi.refreshAll(ctx);
            if (done != null) done.done(errors);
            return;
        }
        String id = ids.get(i);
        List<String> cmds = new ArrayList<>();
        for (String c : commands) cmds.add(resolveRelative(ctx, id, c));
        LampLink.run(ctx, id, cmds, (error, state) -> {
            if (error != null) errors.add(LampConfig.name(ctx, id) + ": " + error);
            if (state != null) LampConfig.setState(ctx, id, state.on, state.bri);
            runFrom(ctx, ids, i + 1, commands, errors, done);
        });
    }

    /**
     * Android allows a foreground broadcast (a widget tap) only 10 s before it declares the
     * app unresponsive and kills it. A reachable lamp answers in 1-3 s; for one that isn't,
     * the receiver is released after this long and the session finishes on its own.
     */
    private static final long RECEIVER_BUDGET_MS = 8500;

    /** For broadcast receivers: keeps the receiver alive while the lamps answer - within limits. */
    public static void runAsync(BroadcastReceiver.PendingResult pending, Context ctx, List<String> ids, List<String> commands, @Nullable Done done) {
        Handler main = new Handler(Looper.getMainLooper());
        AtomicBoolean released = new AtomicBoolean(false);
        Runnable release = () -> {
            if (released.compareAndSet(false, true)) pending.finish();
        };
        main.postDelayed(release, RECEIVER_BUDGET_MS);
        run(ctx, ids, commands, (errors) -> {
            if (done != null) done.done(errors);
            main.removeCallbacks(release);
            release.run();
        });
    }

    public static void toastErrors(Context ctx, List<String> errors) {
        if (!errors.isEmpty()) Toast.makeText(ctx, String.join("\n", errors), Toast.LENGTH_LONG).show();
    }

    /** Splits "on; bri 40" into separate commands. */
    public static List<String> split(@Nullable String commands) {
        List<String> out = new ArrayList<>();
        if (commands == null) return out;
        for (String c : commands.split("[;\\n]")) {
            String t = c.trim();
            if (!t.isEmpty()) out.add(t);
        }
        return out;
    }
}
