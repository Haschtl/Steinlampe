package de.kellerbase.quarzlampe.lamp;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import java.util.Arrays;
import java.util.List;

/**
 * The app's own entry point for lamp commands from widgets, tiles and NFC (not exported).
 * A broadcast receiver rather than running the command from the caller directly: goAsync()
 * keeps the process alive until the lamp answered, even when nothing of the app is visible.
 */
public class CommandReceiver extends BroadcastReceiver {

    public static final String ACTION_RUN = "de.kellerbase.quarzlampe.RUN";
    public static final String EXTRA_LAMPS = "lamps";
    public static final String EXTRA_COMMANDS = "commands";
    public static final String EXTRA_TOAST = "toast";

    public static Intent intent(Context ctx, String[] lamps, String[] commands, boolean toastErrors) {
        return new Intent(ctx, CommandReceiver.class)
            .setAction(ACTION_RUN)
            .putExtra(EXTRA_LAMPS, lamps)
            .putExtra(EXTRA_COMMANDS, commands)
            .putExtra(EXTRA_TOAST, toastErrors);
    }

    @Override
    public void onReceive(Context ctx, Intent intent) {
        if (!ACTION_RUN.equals(intent.getAction())) return;
        String[] lamps = intent.getStringArrayExtra(EXTRA_LAMPS);
        String[] cmds = intent.getStringArrayExtra(EXTRA_COMMANDS);
        if (lamps == null || lamps.length == 0 || cmds == null || cmds.length == 0) return;
        List<String> ids = Arrays.asList(lamps);
        LampUi.setBusy(ctx, ids, true);
        boolean toast = intent.getBooleanExtra(EXTRA_TOAST, true);
        LampCommands.runAsync(goAsync(), ctx, ids, Arrays.asList(cmds), (errors) -> {
            LampUi.setBusy(ctx, ids, false);
            if (toast) LampCommands.toastErrors(ctx, errors);
        });
    }
}
