// SPDX-License-Identifier: GPL-3.0-or-later
package org.helixscreen.app;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.util.Log;

/**
 * Turns kiosk mode on or off: the KioskHome alias (HOME intent filter) and
 * the kiosk flag KioskBootReceiver reads at boot. The flag is separate from
 * the alias because Fire OS disables a third-party home activity at boot. It has no UI and is guarded
 * by android.permission.DUMP, which adb's shell holds and ordinary apps
 * cannot, so only someone at a computer with USB debugging can flip it:
 *   adb shell am start -n org.helixscreen.app/.KioskSwitchActivity --ez enable true
 *   adb shell am start -n org.helixscreen.app/.KioskSwitchActivity --ez enable false
 * Turning it on also brings HelixScreen to the front.
 */
public class KioskSwitchActivity extends Activity {
    static final String PREFS = "kiosk";
    static final String KEY_KIOSK = "enabled";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Intent intent = getIntent();
        if (intent != null && intent.hasExtra("enable")) {
            boolean enable = intent.getBooleanExtra("enable", false);
            getSharedPreferences(PREFS, MODE_PRIVATE).edit()
                    .putBoolean(KEY_KIOSK, enable).commit();
            getPackageManager().setComponentEnabledSetting(
                    new ComponentName(this, "org.helixscreen.app.KioskHome"),
                    enable ? PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                           : PackageManager.COMPONENT_ENABLED_STATE_DEFAULT,
                    PackageManager.DONT_KILL_APP);
            Log.i("HelixScreen", "kiosk mode " + (enable ? "on" : "off"));
            if (enable) {
                startActivity(new Intent(this, HelixActivity.class)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            }
        } else {
            Log.w("HelixScreen", "KioskSwitchActivity needs the boolean extra 'enable'");
        }
        finish();
    }
}
