package de.kellerbase.quarzlampe.automation;

import android.content.Context;
import androidx.annotation.Nullable;
import de.kellerbase.quarzlampe.lamp.LampConfig;
import java.util.ArrayList;
import java.util.List;

/** Which lamps a command from Tasker or an NFC tag goes to. */
final class Targets {

    private Targets() {}

    /**
     * The lamps named in {@code lampRefs} (MACs or names, comma separated) - or, if none are
     * named, every lamp released for automation. Lamps not released for automation are left
     * out either way.
     */
    static List<String> resolve(Context ctx, @Nullable String lampRefs) {
        List<String> allowed = LampConfig.withFlag(ctx, "automation");
        if (lampRefs == null || lampRefs.trim().isEmpty()) return allowed;
        List<String> out = new ArrayList<>();
        for (String ref : lampRefs.split(",")) {
            String id = LampConfig.resolve(ctx, ref);
            if (id != null && allowed.contains(id) && !out.contains(id)) out.add(id);
        }
        return out;
    }

    static List<String> allowedCommands(List<String> cmds) {
        List<String> out = new ArrayList<>();
        for (String c : cmds) if (de.kellerbase.quarzlampe.lamp.LampCommands.allowedExternally(c)) out.add(c);
        return out;
    }
}
