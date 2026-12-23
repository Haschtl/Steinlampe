package de.kellerbase.quarzlampe.wake;

import android.app.AlarmManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import androidx.annotation.Nullable;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import java.util.Iterator;
import org.json.JSONObject;

/**
 * Alarm sync: before the phone's next alarm (whatever clock app set it), each lamp with
 * alarm sync on starts its sunrise ("wake"), so that it reaches full brightness when the
 * alarm rings. The lamp has no clock of its own, so the phone triggers it at the right time.
 */
public final class WakeScheduler {

    static final String ACTION_FIRE = "de.kellerbase.quarzlampe.WAKE_FIRE";
    static final String EXTRA_LAMP = "lamp";
    static final String EXTRA_ALARM = "alarm";
    /** A sunrise shorter than this isn't worth starting (alarm too close). */
    static final long MIN_FADE_MS = 60_000;
    /** After the lamp couldn't be reached: wait this long before the next attempt. */
    static final long RETRY_MS = 120_000;

    private WakeScheduler() {}

    /** The next alarm the phone will ring, in ms since epoch, or 0. */
    public static long nextAlarm(Context ctx) {
        AlarmManager am = (AlarmManager) ctx.getSystemService(Context.ALARM_SERVICE);
        AlarmManager.AlarmClockInfo info = am == null ? null : am.getNextAlarmClock();
        return info == null ? 0 : info.getTriggerTime();
    }

    public static boolean canExact(Context ctx) {
        AlarmManager am = (AlarmManager) ctx.getSystemService(Context.ALARM_SERVICE);
        return Build.VERSION.SDK_INT < 31 || (am != null && am.canScheduleExactAlarms());
    }

    static long leadMs(JSONObject wake) {
        return Math.max(1, wake.optInt("leadMin", 20)) * 60_000L;
    }

    /** (Re)plans every lamp's start time; call whenever the alarm or the settings change. */
    public static void reschedule(Context ctx) {
        AlarmManager am = (AlarmManager) ctx.getSystemService(Context.ALARM_SERVICE);
        if (am == null) return;
        long alarm = nextAlarm(ctx);
        JSONObject lamps = LampConfig.load(ctx).optJSONObject("lamps");
        Iterator<String> it = lamps.keys();
        while (it.hasNext()) {
            String id = it.next();
            JSONObject lamp = lamps.optJSONObject(id);
            JSONObject wake = lamp.optJSONObject("wake");
            PendingIntent pi = pending(ctx, id, alarm);
            am.cancel(pi);
            if (wake == null || !wake.optBoolean("enabled") || alarm == 0) continue;
            if (lamp.optLong("wakeFiredFor", 0) == alarm) continue; // already started for this alarm
            long start = alarm - leadMs(wake);
            long now = System.currentTimeMillis();
            if (start <= now) {
                // Alarm closer than the lead time: start right away if it's still worth it -
                // but after a failed attempt (lamp unreachable) only every RETRY_MS.
                if (alarm - now < MIN_FADE_MS) continue;
                start = Math.max(now + 1000, lamp.optLong("wakeRetryAt", 0));
            }
            if (canExact(ctx)) am.setExactAndAllowWhileIdle(AlarmManager.RTC_WAKEUP, start, pi);
            else am.setAndAllowWhileIdle(AlarmManager.RTC_WAKEUP, start, pi);
        }
    }

    /** When each lamp's sunrise starts for the next alarm (ms), for the settings screen. */
    @Nullable
    public static Long startFor(Context ctx, String lampId) {
        long alarm = nextAlarm(ctx);
        JSONObject lamp = LampConfig.lamp(ctx, lampId);
        JSONObject wake = lamp == null ? null : lamp.optJSONObject("wake");
        if (alarm == 0 || wake == null || !wake.optBoolean("enabled")) return null;
        return alarm - leadMs(wake);
    }

    static Intent fireIntent(Context ctx, String lampId, long alarm) {
        return new Intent(ctx, WakeReceiver.class)
            .setAction(ACTION_FIRE)
            .setData(Uri.parse("quarzlampe-wake://" + lampId))
            .putExtra(EXTRA_LAMP, lampId)
            .putExtra(EXTRA_ALARM, alarm);
    }

    private static PendingIntent pending(Context ctx, String lampId, long alarm) {
        // Same data URI per lamp = same PendingIntent, so cancel() hits the planned one.
        return PendingIntent.getBroadcast(ctx, 0, fireIntent(ctx, lampId, alarm), PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
    }
}
