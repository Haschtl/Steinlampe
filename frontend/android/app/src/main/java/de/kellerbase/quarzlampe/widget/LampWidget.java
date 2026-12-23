package de.kellerbase.quarzlampe.widget;

import android.app.PendingIntent;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProvider;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.widget.RemoteViews;
import androidx.annotation.Nullable;
import de.kellerbase.quarzlampe.MainActivity;
import de.kellerbase.quarzlampe.R;
import de.kellerbase.quarzlampe.lamp.CommandReceiver;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import de.kellerbase.quarzlampe.lamp.LampUi;

/** Home screen widget for one lamp (chosen when it is placed): power, brightness, profiles 1-3. */
public class LampWidget extends AppWidgetProvider {

    private static final String PREFS = "lamp_widgets";

    static SharedPreferences prefs(Context ctx) {
        return ctx.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static void setLamp(Context ctx, int widgetId, String lampId) {
        prefs(ctx).edit().putString("w" + widgetId, lampId).apply();
    }

    @Nullable
    static String lampOf(Context ctx, int widgetId) {
        return prefs(ctx).getString("w" + widgetId, null);
    }

    public static void updateAll(Context ctx) {
        AppWidgetManager mgr = AppWidgetManager.getInstance(ctx);
        int[] ids = mgr.getAppWidgetIds(new ComponentName(ctx, LampWidget.class));
        for (int id : ids) update(ctx, mgr, id);
    }

    @Override
    public void onUpdate(Context ctx, AppWidgetManager mgr, int[] widgetIds) {
        for (int id : widgetIds) update(ctx, mgr, id);
    }

    @Override
    public void onDeleted(Context ctx, int[] widgetIds) {
        SharedPreferences.Editor e = prefs(ctx).edit();
        for (int id : widgetIds) e.remove("w" + id);
        e.apply();
    }

    static void update(Context ctx, AppWidgetManager mgr, int widgetId) {
        RemoteViews v = new RemoteViews(ctx.getPackageName(), R.layout.widget_lamp);
        String lamp = lampOf(ctx, widgetId);
        if (lamp == null || LampConfig.lamp(ctx, lamp) == null) {
            v.setTextViewText(R.id.widget_name, ctx.getString(R.string.app_name));
            v.setTextViewText(R.id.widget_state, ctx.getString(R.string.widget_no_lamp));
            PendingIntent open = openApp(ctx);
            v.setOnClickPendingIntent(R.id.widget_root, open);
            v.setOnClickPendingIntent(R.id.widget_power, open);
            mgr.updateAppWidget(widgetId, v);
            return;
        }
        boolean on = LampUi.isOn(ctx, lamp);
        v.setTextViewText(R.id.widget_name, LampConfig.name(ctx, lamp));
        v.setTextViewText(R.id.widget_state, LampUi.stateText(ctx, lamp));
        v.setInt(R.id.widget_power, "setBackgroundResource", on ? R.drawable.widget_power_on : R.drawable.widget_power_off);
        v.setOnClickPendingIntent(R.id.widget_info, openApp(ctx));
        v.setOnClickPendingIntent(R.id.widget_power, command(ctx, widgetId, 0, lamp, "toggle"));
        v.setOnClickPendingIntent(R.id.widget_bri_down, command(ctx, widgetId, 1, lamp, "bri -10"));
        v.setOnClickPendingIntent(R.id.widget_bri_up, command(ctx, widgetId, 2, lamp, "bri +10"));
        v.setOnClickPendingIntent(R.id.widget_p1, command(ctx, widgetId, 3, lamp, "profile load 1"));
        v.setOnClickPendingIntent(R.id.widget_p2, command(ctx, widgetId, 4, lamp, "profile load 2"));
        v.setOnClickPendingIntent(R.id.widget_p3, command(ctx, widgetId, 5, lamp, "profile load 3"));
        mgr.updateAppWidget(widgetId, v);
    }

    private static PendingIntent command(Context ctx, int widgetId, int button, String lamp, String cmd) {
        Intent i = CommandReceiver.intent(ctx, new String[] { lamp }, new String[] { cmd }, true);
        // A distinct data URI per widget and button, or Android would hand every button the
        // same PendingIntent.
        i.setData(Uri.parse("quarzlampe-widget://" + widgetId + "/" + button));
        return PendingIntent.getBroadcast(ctx, widgetId * 16 + button, i, PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
    }

    static PendingIntent openApp(Context ctx) {
        Intent i = new Intent(ctx, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        return PendingIntent.getActivity(ctx, 0, i, PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
    }
}
