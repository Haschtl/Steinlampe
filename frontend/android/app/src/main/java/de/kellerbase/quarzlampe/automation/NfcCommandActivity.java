package de.kellerbase.quarzlampe.automation;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.nfc.NdefMessage;
import android.nfc.NdefRecord;
import android.nfc.NfcAdapter;
import android.os.Build;
import android.os.Bundle;
import android.os.Parcelable;
import android.widget.Toast;
import androidx.annotation.Nullable;
import de.kellerbase.quarzlampe.R;
import de.kellerbase.quarzlampe.lamp.CommandReceiver;
import java.util.ArrayList;
import java.util.List;

/**
 * Runs the command stored on an NFC tag: quarzlampe://cmd?c=toggle&lamp=AA:BB:..
 * (c may repeat; lamp optional, as for Tasker). No screen of its own - it hands the
 * command over and closes again.
 */
public class NfcCommandActivity extends Activity {

    public static final String SCHEME = "quarzlampe";

    @Override
    protected void onCreate(@Nullable Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        handle(getIntent());
        finish();
    }

    private void handle(Intent intent) {
        Uri uri = uriOf(intent);
        if (uri == null || !SCHEME.equals(uri.getScheme()) || !"cmd".equals(uri.getHost())) return;
        List<String> cmds = new ArrayList<>();
        for (String c : uri.getQueryParameters("c")) cmds.addAll(de.kellerbase.quarzlampe.lamp.LampCommands.split(c));
        cmds = Targets.allowedCommands(cmds);
        List<String> lamps = Targets.resolve(this, uri.getQueryParameter("lamp"));
        if (cmds.isEmpty()) return;
        if (lamps.isEmpty()) {
            Toast.makeText(this, R.string.nfc_no_lamp, Toast.LENGTH_LONG).show();
            return;
        }
        sendBroadcast(CommandReceiver.intent(this, lamps.toArray(new String[0]), cmds.toArray(new String[0]), true));
    }

    @Nullable
    @SuppressWarnings("deprecation")
    private static Uri uriOf(Intent intent) {
        if (intent == null) return null;
        if (intent.getData() != null) return intent.getData();
        Parcelable[] raw = Build.VERSION.SDK_INT >= 33
            ? intent.getParcelableArrayExtra(NfcAdapter.EXTRA_NDEF_MESSAGES, NdefMessage.class)
            : intent.getParcelableArrayExtra(NfcAdapter.EXTRA_NDEF_MESSAGES);
        if (raw == null) return null;
        for (Parcelable p : raw) {
            for (NdefRecord r : ((NdefMessage) p).getRecords()) {
                Uri u = r.toUri();
                if (u != null && SCHEME.equals(u.getScheme())) return u;
            }
        }
        return null;
    }
}
