package de.kellerbase.quarzlampe.automation;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;
import de.kellerbase.quarzlampe.lamp.LampCommands;
import java.util.List;

/**
 * Commands from other apps (Tasker, Automate, MacroDroid, ...): a broadcast intent with
 * action {@value #ACTION}, extra "command" (e.g. "on", "bri 40", "profile load 2"; several
 * separated by ";") and optionally "lamp" (lamp name or MAC, several comma separated).
 * Only lamps released for automation in the app react; see LampCommands for which commands
 * are accepted.
 */
public class AutomationReceiver extends BroadcastReceiver {

    public static final String ACTION = "de.kellerbase.quarzlampe.COMMAND";

    @Override
    public void onReceive(Context ctx, Intent intent) {
        if (!ACTION.equals(intent.getAction())) return;
        List<String> cmds = Targets.allowedCommands(LampCommands.split(intent.getStringExtra("command")));
        List<String> lamps = Targets.resolve(ctx, intent.getStringExtra("lamp"));
        if (cmds.isEmpty() || lamps.isEmpty()) {
            Log.w("Automation", "ignored: no allowed command or no lamp released for automation");
            return;
        }
        LampCommands.runAsync(goAsync(), ctx, lamps, cmds, null);
    }
}
