package org.helixscreen.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;
import android.util.Log;

/**
 * Local network access (ACCESS_LOCAL_NETWORK, API 37+).
 *
 * Moonraker lives on the LAN, so every connection depends on this permission once the
 * app targets API 37. Below API 37, or while targetSdk is under 37, the platform grants
 * it implicitly and nothing is asked. The permission is named by string because
 * compileSdk 36 has no constant for it.
 */
final class LocalNetworkPermission {
    static final String PERMISSION = "android.permission.ACCESS_LOCAL_NETWORK";
    static final int REQUEST_CODE = 0x1A17;
    static final int MIN_SDK = 37;

    private static final String TAG = "HelixLocalNet";

    private LocalNetworkPermission() {}

    /** True when this device enforces the permission and it must be requested at runtime. */
    static boolean isEnforcedOn(int sdkInt) {
        return sdkInt >= MIN_SDK;
    }

    /** Whether to show the permission prompt now. */
    static boolean shouldRequest(int sdkInt, boolean granted, boolean alreadyAskedThisLaunch) {
        return isEnforcedOn(sdkInt) && !granted && !alreadyAskedThisLaunch;
    }

    /** Whether a permission-result callback means the user refused local network access. */
    static boolean isDenial(int requestCode, String[] permissions, int[] results) {
        if (requestCode != REQUEST_CODE || permissions == null || results == null) return false;
        for (int i = 0; i < permissions.length && i < results.length; i++) {
            if (PERMISSION.equals(permissions[i])) {
                return results[i] != PackageManager.PERMISSION_GRANTED;
            }
        }
        return false;
    }

    static boolean isGranted(Activity a) {
        return a.checkSelfPermission(PERMISSION) == PackageManager.PERMISSION_GRANTED;
    }

    /** Asks for the permission when the platform enforces it and it is not yet granted. */
    static void requestIfNeeded(Activity a, boolean alreadyAskedThisLaunch) {
        boolean granted = !isEnforcedOn(Build.VERSION.SDK_INT) || isGranted(a);
        if (!shouldRequest(Build.VERSION.SDK_INT, granted, alreadyAskedThisLaunch)) return;
        Log.i(TAG, "requesting " + PERMISSION);
        a.requestPermissions(new String[] {PERMISSION}, REQUEST_CODE);
    }

    /** Explains a refusal and offers the app's settings page. */
    static void showDeniedDialog(Activity a) {
        if (a.isFinishing()) return;
        Log.w(TAG, "local network access denied");
        new AlertDialog.Builder(a)
            .setTitle(R.string.local_network_denied_title)
            .setMessage(R.string.local_network_denied_message)
            .setPositiveButton(R.string.local_network_open_settings, (d, w) -> {
                Intent i = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                                      Uri.fromParts("package", a.getPackageName(), null));
                try {
                    a.startActivity(i);
                } catch (RuntimeException e) {
                    Log.w(TAG, "settings page unavailable: " + e);
                }
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }
}
