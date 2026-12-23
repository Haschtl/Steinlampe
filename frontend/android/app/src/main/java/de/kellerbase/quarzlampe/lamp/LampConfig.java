package de.kellerbase.quarzlampe.lamp;

import android.content.Context;
import android.content.SharedPreferences;
import androidx.annotation.Nullable;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Everything the app's Android features know about lamps, kept natively so they work while
 * the app (and its web UI) is closed. One JSON document in SharedPreferences:
 *
 * <pre>
 * { "lastLamp": "AA:BB:..",
 *   "lamps": { "AA:BB:..": {
 *       "name": "Wohnzimmer",
 *       "tile": 0,                                  // quick settings tile slot 1-3, 0 = none
 *       "automation": false,                        // Tasker + NFC may control it
 *       "notify": { "enabled": false, "apps": ["com.whatsapp"], "pattern": "" },
 *       "wake": { "enabled": false, "leadMin": 20, "bri": 0 },  // bri 0 = lamp's own
 *       "onAir": false,                             // on while a call is running (notify/OnAir)
 *       "state": { "on": true, "bri": 60, "at": 1700000000000 } // last seen, for widgets/tiles
 *   } } }
 * </pre>
 *
 * The web UI edits it through LampBridgePlugin (get/set the whole document); the native
 * features read it. Ids are the lamps' Bluetooth MAC addresses.
 */
public final class LampConfig {

    private static final String PREFS = "lamp_config";
    private static final String KEY = "config";
    private static final Object LOCK = new Object();

    private LampConfig() {}

    private static SharedPreferences prefs(Context ctx) {
        return ctx.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    public static JSONObject load(Context ctx) {
        synchronized (LOCK) {
            try {
                JSONObject o = new JSONObject(prefs(ctx).getString(KEY, "{}"));
                if (!o.has("lamps")) o.put("lamps", new JSONObject());
                return o;
            } catch (JSONException e) {
                return emptyConfig();
            }
        }
    }

    public static void save(Context ctx, JSONObject config) {
        synchronized (LOCK) {
            prefs(ctx).edit().putString(KEY, config.toString()).apply();
        }
    }

    private static JSONObject emptyConfig() {
        JSONObject o = new JSONObject();
        try {
            o.put("lamps", new JSONObject());
        } catch (JSONException ignored) {}
        return o;
    }

    /** Read-modify-write under one lock, so a state update can't drop a settings change. */
    public interface Edit {
        void apply(JSONObject config) throws JSONException;
    }

    public static void edit(Context ctx, Edit edit) {
        synchronized (LOCK) {
            JSONObject c = load(ctx);
            try {
                edit.apply(c);
            } catch (JSONException e) {
                return;
            }
            save(ctx, c);
        }
    }

    /** Per-lamp fields only the native side writes; the web UI's copy of them can be stale. */
    private static final String[] NATIVE_FIELDS = {"state", "wakeFiredFor", "wakeRetryAt"};

    /** Applies settings from the web UI, keeping the natively owned fields from the stored document. */
    public static void replaceSettings(Context ctx, JSONObject incoming) {
        edit(ctx, (c) -> {
            JSONObject oldLamps = c.optJSONObject("lamps");
            JSONObject newLamps = incoming.optJSONObject("lamps");
            if (newLamps == null) newLamps = new JSONObject();
            Iterator<String> it = newLamps.keys();
            while (it.hasNext()) {
                String id = it.next();
                JSONObject old = oldLamps == null ? null : oldLamps.optJSONObject(id);
                JSONObject lamp = newLamps.getJSONObject(id);
                for (String k : NATIVE_FIELDS) {
                    if (old != null && old.has(k)) lamp.put(k, old.get(k));
                    else lamp.remove(k);
                }
            }
            c.put("lamps", newLamps);
            if (incoming.has("lastLamp")) c.put("lastLamp", incoming.get("lastLamp"));
        });
    }

    /** A lamp the app just connected to: known from now on, and the most recent one. */
    public static void rememberLamp(Context ctx, String id, @Nullable String name) {
        edit(ctx, (c) -> {
            JSONObject lamps = c.getJSONObject("lamps");
            JSONObject lamp = lamps.optJSONObject(id);
            if (lamp == null) {
                lamp = new JSONObject();
                lamps.put(id, lamp);
            }
            if (name != null && !name.isEmpty()) lamp.put("name", name);
            else if (!lamp.has("name")) lamp.put("name", "Quarzlampe");
            c.put("lastLamp", id);
        });
    }

    public static void forgetLamp(Context ctx, String id) {
        edit(ctx, (c) -> {
            c.getJSONObject("lamps").remove(id);
            if (id.equals(c.optString("lastLamp"))) c.remove("lastLamp");
        });
    }

    public static void setState(Context ctx, String id, boolean on, float bri) {
        edit(ctx, (c) -> {
            JSONObject lamp = c.getJSONObject("lamps").optJSONObject(id);
            if (lamp == null) return;
            JSONObject s = new JSONObject();
            s.put("on", on);
            s.put("bri", Math.round(bri));
            s.put("at", System.currentTimeMillis());
            lamp.put("state", s);
        });
    }

    @Nullable
    public static JSONObject lamp(Context ctx, @Nullable String id) {
        if (id == null) return null;
        return load(ctx).optJSONObject("lamps").optJSONObject(id);
    }

    public static String name(Context ctx, String id) {
        JSONObject l = lamp(ctx, id);
        return l == null ? "Quarzlampe" : l.optString("name", "Quarzlampe");
    }

    public static List<String> ids(Context ctx) {
        List<String> out = new ArrayList<>();
        Iterator<String> it = load(ctx).optJSONObject("lamps").keys();
        while (it.hasNext()) out.add(it.next());
        return out;
    }

    /** The lamp assigned to a quick settings tile slot (1-3), or null. */
    @Nullable
    public static String lampForTile(Context ctx, int slot) {
        JSONObject lamps = load(ctx).optJSONObject("lamps");
        Iterator<String> it = lamps.keys();
        while (it.hasNext()) {
            String id = it.next();
            if (lamps.optJSONObject(id).optInt("tile", 0) == slot) return id;
        }
        return null;
    }

    /** Resolves a lamp reference from outside (Tasker, NFC): a MAC or a lamp name. */
    @Nullable
    public static String resolve(Context ctx, @Nullable String ref) {
        if (ref == null || ref.trim().isEmpty()) return null;
        String r = ref.trim();
        JSONObject lamps = load(ctx).optJSONObject("lamps");
        Iterator<String> it = lamps.keys();
        while (it.hasNext()) {
            String id = it.next();
            if (id.equalsIgnoreCase(r) || lamps.optJSONObject(id).optString("name").equalsIgnoreCase(r)) return id;
        }
        return null;
    }

    public static List<String> withFlag(Context ctx, String flag) {
        List<String> out = new ArrayList<>();
        JSONObject lamps = load(ctx).optJSONObject("lamps");
        Iterator<String> it = lamps.keys();
        while (it.hasNext()) {
            String id = it.next();
            if (lamps.optJSONObject(id).optBoolean(flag, false)) out.add(id);
        }
        return out;
    }
}
