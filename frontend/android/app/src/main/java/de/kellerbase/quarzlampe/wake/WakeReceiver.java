package de.kellerbase.quarzlampe.wake;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import de.kellerbase.quarzlampe.lamp.LampCommands;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import java.util.Collections;
import org.json.JSONObject;

/** Starts a lamp's sunrise when planned, and re-plans whenever the phone's alarm changes. */
public class WakeReceiver extends BroadcastReceiver {

    @Override
    public void onReceive(Context ctx, Intent intent) {
        String action = intent.getAction();
        if (!WakeScheduler.ACTION_FIRE.equals(action)) {
            // NEXT_ALARM_CLOCK_CHANGED, BOOT_COMPLETED, app updated, exact-alarm permission changed
            WakeScheduler.reschedule(ctx);
            return;
        }
        String id = intent.getStringExtra(WakeScheduler.EXTRA_LAMP);
        long alarm = intent.getLongExtra(WakeScheduler.EXTRA_ALARM, 0);
        JSONObject lamp = LampConfig.lamp(ctx, id);
        JSONObject wake = lamp == null ? null : lamp.optJSONObject("wake");
        if (wake == null || !wake.optBoolean("enabled")) return;
        // The alarm may have moved since this was planned: go by the current one.
        long current = WakeScheduler.nextAlarm(ctx);
        if (current != 0) alarm = current;
        // Not time yet (this receiver is reachable from outside for the system's alarm
        // broadcasts, so don't trust the trigger itself): just plan it properly.
        if (alarm - System.currentTimeMillis() > WakeScheduler.leadMs(wake) + 120_000) {
            WakeScheduler.reschedule(ctx);
            return;
        }
        long fadeMs = Math.min(WakeScheduler.leadMs(wake), alarm - System.currentTimeMillis());
        if (fadeMs < WakeScheduler.MIN_FADE_MS) {
            WakeScheduler.reschedule(ctx);
            return;
        }
        final long firedFor = alarm;
        LampConfig.edit(ctx, (c) -> {
            JSONObject l = c.getJSONObject("lamps").getJSONObject(id);
            l.put("wakeFiredFor", firedFor);
            l.remove("wakeRetryAt");
        });
        String cmd = "wake " + (fadeMs / 1000);
        int bri = wake.optInt("bri", 0);
        if (bri > 0) cmd += " bri=" + bri;
        LampCommands.runAsync(goAsync(), ctx, Collections.singletonList(id), Collections.singletonList(cmd), (errors) -> {
            if (!errors.isEmpty()) {
                // Not reached (lamp unplugged/out of range): try again in a while.
                long retryAt = System.currentTimeMillis() + WakeScheduler.RETRY_MS;
                LampConfig.edit(ctx, (c) -> {
                    JSONObject l = c.getJSONObject("lamps").getJSONObject(id);
                    l.remove("wakeFiredFor");
                    l.put("wakeRetryAt", retryAt);
                });
            }
            WakeScheduler.reschedule(ctx);
        });
    }
}
