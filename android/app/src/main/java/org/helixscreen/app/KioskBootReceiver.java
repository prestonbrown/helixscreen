// SPDX-License-Identifier: GPL-3.0-or-later
package org.helixscreen.app;

import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.util.Log;

/**
 * Starts HelixScreen at boot on a kiosk install, i.e. when the KioskHome alias
 * has been enabled (see HelixActivity#applyKioskHomeExtra). Fire OS pins the
 * home role to its own protected launcher, so the HOME filter alone never
 * brings HelixScreen up there; this receiver does. On every other install the
 * alias is disabled and the receiver does nothing.
 */
public class KioskBootReceiver extends BroadcastReceiver {
    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null || !Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction())) return;

        int state = context.getPackageManager().getComponentEnabledSetting(
                new ComponentName(context, "org.helixscreen.app.KioskHome"));
        if (state != PackageManager.COMPONENT_ENABLED_STATE_ENABLED) return;

        Log.i("HelixScreen", "kiosk install: starting HelixScreen at boot");
        Intent launch = new Intent(context, HelixActivity.class);
        launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        context.startActivity(launch);
    }
}
