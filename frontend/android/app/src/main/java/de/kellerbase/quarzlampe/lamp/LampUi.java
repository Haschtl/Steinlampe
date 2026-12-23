package de.kellerbase.quarzlampe.lamp;

import android.content.ComponentName;
import android.content.Context;
import android.service.quicksettings.TileService;
import de.kellerbase.quarzlampe.tile.QuickTile1;
import de.kellerbase.quarzlampe.tile.QuickTile2;
import de.kellerbase.quarzlampe.tile.QuickTile3;
import de.kellerbase.quarzlampe.widget.LampWidget;
import java.util.Collection;
import java.util.HashSet;
import java.util.Set;

/** Keeps widgets and quick settings tiles showing each lamp's current state. */
public final class LampUi {

    private static final Set<String> BUSY = new HashSet<>();

    private LampUi() {}

    public static synchronized boolean isBusy(String id) {
        return BUSY.contains(id);
    }

    public static void setBusy(Context ctx, Collection<String> ids, boolean busy) {
        synchronized (LampUi.class) {
            if (busy) BUSY.addAll(ids);
            else BUSY.removeAll(ids);
        }
        refreshAll(ctx);
    }

    public static void refreshAll(Context ctx) {
        Context app = ctx.getApplicationContext();
        LampWidget.updateAll(app);
        for (Class<?> c : new Class<?>[] { QuickTile1.class, QuickTile2.class, QuickTile3.class }) {
            try {
                TileService.requestListeningState(app, new ComponentName(app, c));
            } catch (Exception ignored) {
                // not added to the quick settings panel
            }
        }
    }

    /** "On · 60 %" / "Off" / "…" for widgets and tiles. */
    public static String stateText(Context ctx, String id) {
        if (isBusy(id)) return "…";
        org.json.JSONObject lamp = LampConfig.lamp(ctx, id);
        org.json.JSONObject st = lamp == null ? null : lamp.optJSONObject("state");
        if (st == null) return "";
        return st.optBoolean("on") ? ctx.getString(de.kellerbase.quarzlampe.R.string.state_on, st.optInt("bri")) : ctx.getString(de.kellerbase.quarzlampe.R.string.state_off);
    }

    public static boolean isOn(Context ctx, String id) {
        org.json.JSONObject lamp = LampConfig.lamp(ctx, id);
        org.json.JSONObject st = lamp == null ? null : lamp.optJSONObject("state");
        return st != null && st.optBoolean("on");
    }
}
