package de.kellerbase.quarzlampe.tile;

import android.app.PendingIntent;
import android.content.Intent;
import android.os.Build;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;
import de.kellerbase.quarzlampe.MainActivity;
import de.kellerbase.quarzlampe.R;
import de.kellerbase.quarzlampe.lamp.CommandReceiver;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import de.kellerbase.quarzlampe.lamp.LampUi;

/**
 * Quick settings tile: switches the lamp assigned to its slot on and off. There are three
 * (Android only offers tiles declared up front), each assigned to a lamp in the app.
 */
public abstract class QuickTileBase extends TileService {

    protected abstract int slot();

    @Override
    public void onTileAdded() {
        refresh();
    }

    @Override
    public void onStartListening() {
        refresh();
    }

    private void refresh() {
        Tile tile = getQsTile();
        if (tile == null) return;
        String lamp = LampConfig.lampForTile(this, slot());
        if (lamp == null) {
            tile.setLabel(getString(R.string.tile_label, slot()));
            if (Build.VERSION.SDK_INT >= 29) tile.setSubtitle(getString(R.string.tile_unassigned));
            tile.setState(Tile.STATE_INACTIVE);
        } else {
            tile.setLabel(LampConfig.name(this, lamp));
            if (Build.VERSION.SDK_INT >= 29) tile.setSubtitle(LampUi.stateText(this, lamp));
            tile.setState(LampUi.isOn(this, lamp) ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
        }
        tile.updateTile();
    }

    @Override
    public void onClick() {
        String lamp = LampConfig.lampForTile(this, slot());
        if (lamp == null) {
            openApp();
            return;
        }
        sendBroadcast(CommandReceiver.intent(this, new String[] { lamp }, new String[] { "toggle" }, true));
    }

    @SuppressWarnings("deprecation")
    private void openApp() {
        Intent i = new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        if (Build.VERSION.SDK_INT >= 34) {
            startActivityAndCollapse(PendingIntent.getActivity(this, 0, i, PendingIntent.FLAG_IMMUTABLE));
        } else {
            startActivityAndCollapse(i);
        }
    }
}
