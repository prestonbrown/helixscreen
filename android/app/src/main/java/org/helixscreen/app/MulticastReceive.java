package org.helixscreen.app;

import android.content.Context;
import android.net.wifi.WifiManager;
import android.util.Log;

/**
 * Inbound multicast for mDNS discovery.
 *
 * Android drops multicast addressed to the device unless an app holds a
 * WifiManager.MulticastLock, and holding one costs battery. Native code says when a
 * browse wants it (helix::MulticastReceiveHold); the lock is held only while that is
 * true AND the activity is in the foreground.
 */
final class MulticastReceive {
    private static final String TAG = "HelixMulticast";

    private static boolean sWanted;
    private static boolean sForeground;
    private static WifiManager.MulticastLock sLock;

    private MulticastReceive() {}

    /** Whether the lock should be held for these two facts. */
    static boolean shouldHold(boolean wanted, boolean foreground) {
        return wanted && foreground;
    }

    /** From native code (any thread). */
    static synchronized void setWanted(Context ctx, boolean wanted) {
        sWanted = wanted;
        apply(ctx);
    }

    /** From the activity's lifecycle: true in onResume, false in onPause and onDestroy. */
    static synchronized void setForeground(Context ctx, boolean foreground) {
        sForeground = foreground;
        apply(ctx);
    }

    private static void apply(Context ctx) {
        boolean hold = shouldHold(sWanted, sForeground);
        if (hold && sLock == null && ctx != null) {
            WifiManager wifi =
                (WifiManager) ctx.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            if (wifi == null) {
                Log.w(TAG, "no WifiManager; mDNS answers may not arrive");
                return;
            }
            sLock = wifi.createMulticastLock("helixscreen-mdns");
            sLock.setReferenceCounted(false);
        }
        if (sLock == null) return;
        try {
            if (hold && !sLock.isHeld()) {
                sLock.acquire();
                Log.i(TAG, "multicast lock acquired");
            } else if (!hold && sLock.isHeld()) {
                sLock.release();
                Log.i(TAG, "multicast lock released");
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "multicast lock " + (hold ? "acquire" : "release") + " failed: " + e);
        }
    }
}
