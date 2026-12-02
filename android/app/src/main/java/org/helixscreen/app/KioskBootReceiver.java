// SPDX-License-Identifier: GPL-3.0-or-later
package org.helixscreen.app;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

/**
 * Starts HelixScreen at boot on a kiosk install, i.e. once KioskSwitchActivity
 * has turned kiosk mode on. Fire OS 7 (Android 9) pins the home role to its
 * own protected launcher, so the HOME filter alone never brings HelixScreen up
 * there; this receiver does. On every other install the flag is off and the
 * receiver does nothing. Android 10 and later
 * refuse activity starts from a boot receiver; there the HOME alias, picked
 * as the home app, is what brings HelixScreen up.
 */
public class KioskBootReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null || !Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction())) return;

        boolean kiosk = context.getSharedPreferences(KioskSwitchActivity.PREFS, Context.MODE_PRIVATE)
                .getBoolean(KioskSwitchActivity.KEY_KIOSK, false);
        if (!kiosk) return;

        Log.i("HelixScreen", "kiosk install: starting HelixScreen at boot");
        Intent launch = new Intent(context, HelixActivity.class);
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        context.startActivity(launch);
    }
}
