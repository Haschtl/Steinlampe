package de.kellerbase.quarzlampe.notify;

import android.app.Notification;
import android.content.ComponentName;
import android.content.Context;
import android.provider.Settings;
import android.service.notification.NotificationListenerService;
import android.service.notification.StatusBarNotification;
import de.kellerbase.quarzlampe.lamp.LampCommands;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import org.json.JSONArray;
import org.json.JSONObject;

/**
 * Lets a lamp blink when a notification from one of the apps chosen for it arrives. Silent
 * while Do Not Disturb is on, and never for ongoing notifications (music, navigation) or for
 * an update of a notification that is already showing.
 */
public class NotifyListener extends NotificationListenerService {

    /** Per lamp: no second blink within this time, however many notifications arrive. */
    private static final long MIN_INTERVAL_MS = 5000;
    private static final Map<String, Long> lastBlink = new HashMap<>();

    public static boolean hasAccess(Context ctx) {
        String flat = Settings.Secure.getString(ctx.getContentResolver(), "enabled_notification_listeners");
        ComponentName me = new ComponentName(ctx, NotifyListener.class);
        return flat != null && flat.contains(me.flattenToString());
    }

    @Override
    public void onListenerConnected() {
        OnAir.start(this);
    }

    @Override
    public void onListenerDisconnected() {
        OnAir.stop();
    }

    @Override
    public void onNotificationRemoved(StatusBarNotification sbn) {
        if (isCall(sbn)) OnAir.check(this);
    }

    private static boolean isCall(StatusBarNotification sbn) {
        Notification n = sbn == null ? null : sbn.getNotification();
        return n != null && Notification.CATEGORY_CALL.equals(n.category);
    }

    @Override
    public void onNotificationPosted(StatusBarNotification sbn) {
        if (isCall(sbn)) OnAir.check(this);
        if (sbn == null || getPackageName().equals(sbn.getPackageName())) return;
        Notification n = sbn.getNotification();
        if (n == null || sbn.isOngoing()) return;
        if ((n.flags & Notification.FLAG_GROUP_SUMMARY) != 0) return;
        if ((n.flags & Notification.FLAG_ONLY_ALERT_ONCE) != 0 && n.when < System.currentTimeMillis() - 2000) return;
        if (getCurrentInterruptionFilter() > INTERRUPTION_FILTER_ALL) return; // Do Not Disturb

        String pkg = sbn.getPackageName();
        long now = System.currentTimeMillis();
        Map<String, List<String>> byPattern = new HashMap<>();
        JSONObject lamps = LampConfig.load(this).optJSONObject("lamps");
        Iterator<String> it = lamps.keys();
        while (it.hasNext()) {
            String id = it.next();
            JSONObject cfg = lamps.optJSONObject(id).optJSONObject("notify");
            if (cfg == null || !cfg.optBoolean("enabled")) continue;
            if (!contains(cfg.optJSONArray("apps"), pkg)) continue;
            synchronized (lastBlink) {
                Long last = lastBlink.get(id);
                if (last != null && now - last < MIN_INTERVAL_MS) continue;
                lastBlink.put(id, now);
            }
            String pattern = cfg.optString("pattern", "").trim();
            byPattern.computeIfAbsent(pattern, k -> new ArrayList<>()).add(id);
        }
        for (Map.Entry<String, List<String>> e : byPattern.entrySet()) {
            String cmd = e.getKey().isEmpty() ? "notify" : "notify " + e.getKey();
            LampCommands.run(this, e.getValue(), Collections.singletonList(cmd), null);
        }
    }

    private static boolean contains(JSONArray a, String s) {
        if (a == null) return false;
        for (int i = 0; i < a.length(); i++) if (s.equals(a.optString(i))) return true;
        return false;
    }
}
