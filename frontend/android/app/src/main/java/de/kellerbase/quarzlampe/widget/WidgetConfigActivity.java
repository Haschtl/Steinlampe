package de.kellerbase.quarzlampe.widget;

import android.app.Activity;
import android.app.AlertDialog;
import android.appwidget.AppWidgetManager;
import android.content.Intent;
import android.os.Bundle;
import de.kellerbase.quarzlampe.R;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import java.util.List;

/** Asked when a widget is placed (or reconfigured): which lamp it controls. */
public class WidgetConfigActivity extends Activity {

    private int widgetId = AppWidgetManager.INVALID_APPWIDGET_ID;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setResult(RESULT_CANCELED);
        Bundle extras = getIntent().getExtras();
        if (extras != null) widgetId = extras.getInt(AppWidgetManager.EXTRA_APPWIDGET_ID, AppWidgetManager.INVALID_APPWIDGET_ID);
        if (widgetId == AppWidgetManager.INVALID_APPWIDGET_ID) {
            finish();
            return;
        }
        List<String> ids = LampConfig.ids(this);
        if (ids.isEmpty()) {
            new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Light_Dialog_Alert)
                .setTitle(R.string.widget_pick_lamp)
                .setMessage(R.string.no_lamps_yet)
                .setPositiveButton(android.R.string.ok, (d, w) -> finish())
                .setOnCancelListener((d) -> finish())
                .show();
            return;
        }
        String[] names = new String[ids.size()];
        for (int i = 0; i < ids.size(); i++) names[i] = LampConfig.name(this, ids.get(i));
        new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Light_Dialog_Alert)
            .setTitle(R.string.widget_pick_lamp)
            .setItems(names, (d, which) -> choose(ids.get(which)))
            .setOnCancelListener((d) -> finish())
            .show();
    }

    private void choose(String lampId) {
        LampWidget.setLamp(this, widgetId, lampId);
        LampWidget.update(this, AppWidgetManager.getInstance(this), widgetId);
        setResult(RESULT_OK, new Intent().putExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, widgetId));
        finish();
    }
}
