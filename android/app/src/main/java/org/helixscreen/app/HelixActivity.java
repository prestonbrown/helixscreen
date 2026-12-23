package org.helixscreen.app;

import android.annotation.TargetApi;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.MotionEvent;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

import com.google.android.gms.tasks.Tasks;
import com.google.android.play.core.appupdate.AppUpdateInfo;
import com.google.android.play.core.appupdate.AppUpdateManager;
import com.google.android.play.core.appupdate.AppUpdateManagerFactory;
import com.google.android.play.core.appupdate.AppUpdateOptions;
import com.google.android.play.core.install.model.AppUpdateType;
import com.google.android.play.core.install.model.UpdateAvailability;

import org.helixscreen.app.BuildConfig;
import org.libsdl.app.SDLActivity;

/**
 * HelixScreen Android activity.
 * Extends SDLActivity to provide the SDL2 + native code bridge.
 *
 * System UI behavior:
 *   - Default state: status bar AND navigation bar hidden in immersive mode.
 *   - API 30+: Uses WindowInsetsController with transient gesture bars.
 *     System edge-swipe reveals translucent bars that auto-fade. Our explicit
 *     show/hide via the custom swipe gesture uses the 3-second auto-hide timer.
 *   - API 24-29: Uses legacy setSystemUiVisibility with non-sticky IMMERSIVE
 *     flags so the hidden state persists across taps.
 *   - Reveal gesture: a swipe that starts within EDGE_ZONE_DP of the bottom
 *     edge and travels upward more than SWIPE_THRESHOLD_DP shows the nav bar.
 *     LVGL treats the drag as a scroll gesture and cancels any pending click,
 *     so bottom-row app buttons stay tappable without accidental reveals.
 *   - Always-visible mode: setNavBarAlwaysVisible(true) (called from native
 *     when the user toggles the setting) pins the nav bar onscreen and
 *     disables both the swipe reveal and the auto-hide timer. Status bar
 *     stays hidden either way.
 *   - Touch events are never consumed here; SDL / LVGL sees them all.
 */
public class HelixActivity extends SDLActivity {

    /** A swipe must start within this many dp of the bottom edge to arm. */
    private static final int EDGE_ZONE_DP = 32;

    /** Vertical travel required to trigger the reveal, in dp. */
    private static final int SWIPE_THRESHOLD_DP = 16;

    /** Nav bar hides this many ms after the last touch while it is visible. */
    private static final long NAV_HIDE_TIMEOUT_MS = 3000;

    private boolean mNavBarVisible = false;
    private boolean mSwipeArmed = false;
    private float mSwipeStartY = 0f;

    /**
     * User-controlled "keep navbar onscreen" preference (issue #908).
     * Set via the static JNI bridge {@link #setNavBarAlwaysVisible(boolean)}
     * from the C++ DisplaySettingsManager. Static so the value survives
     * activity recreation and can be pushed before onResume.
     */
    private static volatile boolean sNavBarAlwaysVisible = false;

    /** Screen orientation choices, as DisplaySettingsManager stores them. */
    static final int ORIENTATION_AUTO = 0;
    static final int ORIENTATION_LANDSCAPE = 1;
    static final int ORIENTATION_PORTRAIT = 2;

    /** SharedPreferences file and key that keep the orientation choice across launches. */
    private static final String DISPLAY_PREFS = "helix_display";
    private static final String PREF_ORIENTATION = "screen_orientation";

    /**
     * The user's screen orientation choice, pushed from the C++
     * DisplaySettingsManager through {@link #setOrientationPolicy(int)} and kept in
     * SharedPreferences: the window is created, and a recreated activity starts,
     * before native code has read its settings.
     */
    private static volatile int sOrientationPolicy = ORIENTATION_AUTO;

    /**
     * True when the active app theme is light (= system bar icons should be
     * dark for legibility). Updated from {@link #setWindowBackgroundColor}
     * by computing luminance of the screen_bg color.
     */
    private static volatile boolean sLightAppearance = false;

    /**
     * Desired FLAG_KEEP_SCREEN_ON state (issue #1245).
     *
     * SDL2 adds the flag during video init (SDL_video.c disables the screensaver
     * by default), which is what we want while the app is in use — but it never
     * clears it, so the device could never power the panel down. Native
     * DisplayManager releases it when its own Display Sleep timeout fires and
     * re-asserts it on wake, so Android's display timeout genuinely turns the
     * panel off instead of us painting a black rectangle over a lit screen.
     *
     * Static so the value survives activity recreation; {@link #onResume} re-applies
     * it because Android can hand us a brand-new window with default flags.
     * True at startup to match what SDL already did.
     */
    private static volatile boolean sKeepScreenOn = true;

    /**
     * True while a sleep on a panel Android keeps on wants the backlight at its
     * minimum. A touch, a resume or a focus gain ends it here, on the UI thread, so
     * the window stays readable even when native code is slow or stuck.
     */
    private static volatile boolean sWindowDim = false;

    /**
     * Minimum window brightness override that keeps the panel on. 0.0f
     * (BRIGHTNESS_OVERRIDE_OFF) can switch the backlight off entirely on some
     * devices, which risks losing touch; a small positive value never does.
     */
    private static final float DIM_BRIGHTNESS = 0.01f;

    /**
     * Incremented whenever the user gets this window back: every {@link #onResume}
     * and every focus gain. Native code samples it at sleep entry and again while
     * asleep: a change wakes the display, the only "wake" signal available when the
     * user never touches our surface.
     */
    private static volatile int sWakeSeq = 0;

    /** Keeps printer traffic on the connected Wi-Fi; see {@link WifiBinder}. */
    private WifiBinder mWifiBinder;

    private final Handler mHideHandler = new Handler(Looper.getMainLooper());
    private final Runnable mHideRunnable = new Runnable() {
        @Override
        public void run() {
            setNavBarVisible(false);
        }
    };
    private final Runnable mApplySystemUiRunnable = new Runnable() {
        @Override
        public void run() {
            applySystemUi();
        }
    };

    @Override
    protected String[] getLibraries() {
        return new String[]{
            "SDL2",
            // Preloaded so the native side can dlopen("libturbojpeg.so")
            // (prestonbrown/helixscreen#1245). From API 24 the linker namespace
            // model no longer resolves a bare dlopen() against an APK-bundled
            // .so by basename, so libturbojpeg must be entered through the
            // framework load list (SDLActivity calls System.loadLibrary for each
            // entry here). Without it the camera silently falls back to scalar
            // stb_image decode. Listed before "main" because CameraStream
            // constructs on the native thread after libmain loads.
            "turbojpeg",
            "main"
        };
    }

    @Override
    protected String[] getArguments() {
        java.util.List<String> args = new java.util.ArrayList<>();
        if (BuildConfig.DEBUG) {
            args.add("-vv");
        }
        // Launch with: adb shell am start -n org.helixscreen.app/.HelixActivity --ez test true
        if (getIntent() != null && getIntent().getBooleanExtra("test", false)) {
            args.add("--test");
        }
        return args.toArray(new String[0]);
    }

    // =========================================================================
    // System UI management
    // =========================================================================

    private void applySystemUi() {
        Window window = getWindow();
        if (Build.VERSION.SDK_INT >= 30) {
            applySystemUiModern(window);
        } else {
            applySystemUiLegacy(window);
        }
    }

    /**
     * API 30+: WindowInsetsController replaces the deprecated
     * setSystemUiVisibility flags with explicit show/hide calls and a
     * behavior enum that controls how gestures interact with hidden bars.
     */
    private void applySystemUiModern(Window window) {
        if (Build.VERSION.SDK_INT < 30) return;

        WindowInsetsController controller = window.getInsetsController();
        if (controller == null) return;

        // targetSdk 35+ enforces edge-to-edge — setDecorFitsSystemWindows()
        // is a no-op. Inset handling for the pinned-navbar case happens in
        // installNavbarInsetListener() which pads the content view directly.
        window.setDecorFitsSystemWindows(false);

        // Bars stay visible until explicitly hidden (matches legacy non-sticky
        // IMMERSIVE). Required for 3-button nav where users need time to tap
        // back/home/recents. Our 3-second auto-hide timer re-hides them.
        controller.setSystemBarsBehavior(
                WindowInsetsController.BEHAVIOR_DEFAULT);

        if (sNavBarAlwaysVisible) {
            // Pin nav bar, keep status bar hidden.
            controller.hide(WindowInsets.Type.statusBars());
            controller.show(WindowInsets.Type.navigationBars());
        } else if (mNavBarVisible) {
            controller.show(WindowInsets.Type.navigationBars());
        } else {
            controller.hide(WindowInsets.Type.systemBars());
        }

        // Icon color follows the app's own light/dark theme. Without this,
        // some OEMs (Samsung One UI) default to a light navbar with dark
        // icons and a forced white contrast scrim even when we ask for
        // transparent bars.
        int lightMask = WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS
                      | WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS;
        controller.setSystemBarsAppearance(
                sLightAppearance ? lightMask : 0, lightMask);

        // Transparent bars — disable Android's default contrast scrim
        // (API 29+ adds a white scrim behind the nav bar when enforced).
        // NOTE: in 3-button nav mode Samsung One UI ignores both of these
        // and forces a scrim that follows the SYSTEM light/dark theme.
        // Gesture nav mode honors the request.
        window.setNavigationBarColor(Color.TRANSPARENT);
        window.setStatusBarColor(Color.TRANSPARENT);
        window.setNavigationBarContrastEnforced(false);
        window.setStatusBarContrastEnforced(false);
    }

    /**
     * API 24-29: legacy setSystemUiVisibility path.
     * Uses non-sticky IMMERSIVE so HIDE_NAVIGATION persists across taps.
     */
    @SuppressWarnings("deprecation")
    private void applySystemUiLegacy(Window window) {
        int flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                  | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                  | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                  | View.SYSTEM_UI_FLAG_FULLSCREEN;

        if (sLightAppearance) {
            flags |= View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR
                   | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
        }

        if (!mNavBarVisible && !sNavBarAlwaysVisible) {
            flags |= View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                   | View.SYSTEM_UI_FLAG_IMMERSIVE;
        }
        window.getDecorView().setSystemUiVisibility(flags);

        window.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        window.setNavigationBarColor(Color.TRANSPARENT);
        window.setStatusBarColor(Color.TRANSPARENT);
    }

    private void scheduleAutoHide() {
        mHideHandler.removeCallbacks(mHideRunnable);
        mHideHandler.postDelayed(mHideRunnable, NAV_HIDE_TIMEOUT_MS);
    }

    private void setNavBarVisible(boolean visible) {
        if (mNavBarVisible == visible) {
            return;
        }
        mNavBarVisible = visible;
        applySystemUi();
        // Auto-hide is meaningless when the user has pinned the bar.
        if (visible && !sNavBarAlwaysVisible) {
            scheduleAutoHide();
        } else {
            mHideHandler.removeCallbacks(mHideRunnable);
        }
    }

    // =========================================================================
    // Touch handling — custom bottom-edge swipe to reveal nav bar
    // =========================================================================

    @Override
    public boolean dispatchTouchEvent(MotionEvent ev) {
        final float density = getResources().getDisplayMetrics().density;
        final int edgeZonePx = (int) (EDGE_ZONE_DP * density + 0.5f);
        final int swipeThresholdPx = (int) (SWIPE_THRESHOLD_DP * density + 0.5f);
        final int decorHeight = getWindow().getDecorView().getHeight();

        switch (ev.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                endWindowDim();
                if (!mNavBarVisible
                        && !sNavBarAlwaysVisible
                        && decorHeight > 0
                        && ev.getY() >= (decorHeight - edgeZonePx)) {
                    mSwipeArmed = true;
                    mSwipeStartY = ev.getY();
                } else {
                    mSwipeArmed = false;
                }
                if (mNavBarVisible && !sNavBarAlwaysVisible) {
                    scheduleAutoHide();
                }
                break;
            case MotionEvent.ACTION_MOVE:
                if (mSwipeArmed && (mSwipeStartY - ev.getY()) >= swipeThresholdPx) {
                    setNavBarVisible(true);
                    mSwipeArmed = false;
                    // Cancel the touch so LVGL drops any pending click on
                    // bottom-row buttons that overlap the swipe edge zone.
                    ev.setAction(MotionEvent.ACTION_CANCEL);
                    super.dispatchTouchEvent(ev);
                    return true;
                }
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                mSwipeArmed = false;
                break;
        }
        return super.dispatchTouchEvent(ev);
    }

    // =========================================================================
    // Lifecycle — reapply system UI after focus/resume
    // =========================================================================

    @Override
    public void onAttachedToWindow() {
        super.onAttachedToWindow();
        if (Build.VERSION.SDK_INT >= 30) {
            installNavbarInsetListener();
        }
    }

    /**
     * Listen for system-driven navbar visibility changes — Samsung One UI
     * 3-button mode shows the bar on app entry, gesture-nav reveals it on
     * bottom swipe, etc. Our own touch handler doesn't see these because
     * the system consumes the gesture. Without this hook, mNavBarVisible
     * stays out of sync and the 3-second auto-hide timer is never scheduled.
     * API 30+ only: onAttachedToWindow() is the one caller and checks it.
     */
    @TargetApi(30)
    private void installNavbarInsetListener() {
        getWindow().getDecorView().setOnApplyWindowInsetsListener((v, insets) -> {
            boolean navVisibleNow =
                    insets.isVisible(WindowInsets.Type.navigationBars());
            if (navVisibleNow != mNavBarVisible) {
                mNavBarVisible = navVisibleNow;
                if (navVisibleNow && !sNavBarAlwaysVisible) {
                    scheduleAutoHide();
                } else {
                    mHideHandler.removeCallbacks(mHideRunnable);
                }
            }

            // Self-correct: if the user wants the bar pinned but something
            // hid it (SDL's COMMAND_CHANGE_WINDOW_STYLE re-asserts immersive
            // after a fold/unlock resume race), re-assert on the next tick.
            if (sNavBarAlwaysVisible && !navVisibleNow) {
                v.post(() -> {
                    WindowInsetsController c = getWindow().getInsetsController();
                    if (c != null) c.show(WindowInsets.Type.navigationBars());
                });
            }

            // When the user pinned the nav bar, inset the SDL surface so LVGL
            // doesn't render behind it (otherwise the bar overlays widgets,
            // especially on Fold 7 inner display where the bar can sit on the
            // side in landscape). With targetSdk 35 + edge-to-edge enforced,
            // setDecorFitsSystemWindows(true) is a no-op — we have to pad the
            // content view manually from the navbar insets.
            View content = findViewById(android.R.id.content);
            if (content != null) {
                if (sNavBarAlwaysVisible && navVisibleNow) {
                    android.graphics.Insets navIns =
                            insets.getInsets(WindowInsets.Type.navigationBars());
                    content.setPadding(navIns.left, navIns.top,
                                       navIns.right, navIns.bottom);
                } else {
                    content.setPadding(0, 0, 0, 0);
                }
            }
            return v.onApplyWindowInsets(insets);
        });
    }

    /**
     * Back at the home panel, which native code hands over through SDL_AndroidBackButton()
     * on Android TV. The system default finishes the activity below Android 12, closing the
     * app and its printer connection; a TV app goes to the background instead, as the
     * launcher's Home does, and resumes where it was.
     */
    @Override
    public void superOnBackPressed() {
        moveTaskToBack(true);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            // The notification shade and dialogs take the focus without pausing the
            // activity, so closing one gives no onResume.
            sWakeSeq++;
            endWindowDim();
            applySystemUi();
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        // The saved choice applies from the first frame, before native code starts.
        sOrientationPolicy = savedOrientationPolicy(this);
        setRequestedOrientation(requestedOrientationFor(sOrientationPolicy));
        super.onCreate(savedInstanceState);
        // A dim left by a native exit that skipped its wake must not return on this launch.
        sWindowDim = false;
        mWifiBinder = new WifiBinder(this);
        mWifiBinder.start();
        // Asked before the first LAN connect; only the first launch of an activity instance.
        LocalNetworkPermission.requestIfNeeded(this, savedInstanceState != null);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (LocalNetworkPermission.isOwnResult(requestCode)) {
            LocalNetworkPermission.publish(this);
        }
    }

    @Override
    protected void onDestroy() {
        if (mWifiBinder != null) {
            mWifiBinder.stop();
            mWifiBinder = null;
        }
        super.onDestroy();
    }

    @Override
    protected void onResume() {
        super.onResume();
        // A resume means the panel is on again and the app is back in front — the
        // signal native code uses to wake the display (#1245, #2370).
        sWakeSeq++;
        endWindowDim();
        // Android may have recreated the window with default flags, so re-apply
        // the desired keep-screen-on state. We are already on the UI thread here.
        applyKeepScreenOn();
        setRequestedOrientation(requestedOrientationFor(sOrientationPolicy));
        // Local network access may have been granted in system settings meanwhile.
        LocalNetworkPermission.publish(this);
        // SDL's COMMAND_CHANGE_WINDOW_STYLE handler applies immersive-sticky
        // flags asynchronously on the main thread during startup.  Post our
        // reapply to run after those messages drain so we win the race.
        View decor = getWindow().getDecorView();
        decor.removeCallbacks(mApplySystemUiRunnable);
        decor.post(mApplySystemUiRunnable);
    }

    @Override
    protected void onPause() {
        mHideHandler.removeCallbacks(mHideRunnable);
        getWindow().getDecorView().removeCallbacks(mApplySystemUiRunnable);
        super.onPause();
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        // Fold/unfold and other config changes listed in AndroidManifest's
        // android:configChanges do NOT trigger onResume — the activity stays
        // in the resumed state. Without this re-apply, Android resets the
        // system-bar visibility to its defaults and the user's "Keep
        // Navigation Bar" preference appears to revert. (#951)
        View decor = getWindow().getDecorView();
        decor.removeCallbacks(mApplySystemUiRunnable);
        decor.post(mApplySystemUiRunnable);
    }

    /**
     * Legacy visibility change listener for API 24-29.
     * On API 30+ the WindowInsetsController manages bar state directly, so
     * this callback fires but we rely on our own mNavBarVisible tracking.
     */
    @SuppressWarnings("deprecation")
    @Override
    public void onSystemUiVisibilityChange(int visibility) {
        if (Build.VERSION.SDK_INT >= 30) {
            // WindowInsetsController handles everything; ignore legacy callback
            return;
        }
        boolean navVisibleNow = (visibility & View.SYSTEM_UI_FLAG_HIDE_NAVIGATION) == 0;
        if (navVisibleNow == mNavBarVisible) {
            return;
        }
        mNavBarVisible = navVisibleNow;
        if (navVisibleNow) {
            scheduleAutoHide();
        } else {
            mHideHandler.removeCallbacks(mHideRunnable);
        }
    }

    // =========================================================================
    // JNI theme bridge — called from native theme_manager
    // =========================================================================

    /**
     * The requested orientation for a screen orientation choice. Auto follows the
     * sensor and respects the system rotation lock; a lock turns between the two
     * sides of its orientation only.
     */
    static int requestedOrientationFor(int policy) {
        switch (policy) {
            case ORIENTATION_LANDSCAPE:
                return ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE;
            case ORIENTATION_PORTRAIT:
                return ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT;
            default:
                return ActivityInfo.SCREEN_ORIENTATION_FULL_USER;
        }
    }

    /**
     * SDL requests an orientation from the shape of the window it creates, which
     * would lock a landscape window to landscape. The user's choice decides instead.
     */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        sOrientationPolicy = savedOrientationPolicy(this);
        applyOrientationPolicy();
    }

    private static int savedOrientationPolicy(Context ctx) {
        return ctx.getSharedPreferences(DISPLAY_PREFS, Context.MODE_PRIVATE)
                .getInt(PREF_ORIENTATION, ORIENTATION_AUTO);
    }

    private void applyOrientationPolicy() {
        final int requested = requestedOrientationFor(sOrientationPolicy);
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                setRequestedOrientation(requested);
            }
        });
    }

    /**
     * Set the screen orientation choice (0 Auto, 1 Landscape, 2 Portrait). Called
     * from native code via JNI once at startup with the saved value and whenever
     * the user changes it. A rotation reaches native code as a surface resize.
     */
    public static void setOrientationPolicy(final int policy) {
        sOrientationPolicy = policy;
        final Context ctx = SDLActivity.getContext();
        if (!(ctx instanceof HelixActivity)) return;
        ctx.getSharedPreferences(DISPLAY_PREFS, Context.MODE_PRIVATE)
                .edit()
                .putInt(PREF_ORIENTATION, policy)
                .apply();
        ((HelixActivity) ctx).applyOrientationPolicy();
    }

    /**
     * Toggle the "keep navigation bar onscreen" preference (issue #908).
     * Called from native code via JNI when the user flips the setting and
     * once at startup with the persisted value. Status bar stays hidden
     * either way — this affects only the navigation bar.
     *
     * @param alwaysVisible  true to pin nav bar onscreen, false to restore
     *                       the default immersive + swipe-to-reveal behavior
     */
    public static void setNavBarAlwaysVisible(final boolean alwaysVisible) {
        // Update the static flag unconditionally so onResume/onWindowFocusChanged
        // pick it up even if the activity is being created right now.
        sNavBarAlwaysVisible = alwaysVisible;

        final android.content.Context ctx = SDLActivity.getContext();
        if (!(ctx instanceof HelixActivity)) return;
        final HelixActivity helix = (HelixActivity) ctx;
        helix.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                if (alwaysVisible) {
                    helix.mHideHandler.removeCallbacks(helix.mHideRunnable);
                    helix.mNavBarVisible = true;
                } else {
                    // Drop back to immersive on next applySystemUi.
                    helix.mNavBarVisible = false;
                }
                helix.applySystemUi();
            }
        });
    }

    /**
     * Allow or prevent the device from sleeping while HelixScreen is foregrounded
     * (issue #1245). Called from native DisplayManager when its Display Sleep
     * timeout fires (false) and on wake (true).
     *
     * With Display Sleep = "Never" native code never passes false, so a
     * wall-mounted tablet stays lit exactly as before.
     *
     * @param keepOn true to hold the screen awake, false to let Android's own
     *               display timeout power the panel off
     */
    public static void setKeepScreenOn(final boolean keepOn) {
        // Update the static first so onResume picks it up even if the activity is
        // being created right now (same discipline as setNavBarAlwaysVisible).
        sKeepScreenOn = keepOn;

        final android.content.Context ctx = SDLActivity.getContext();
        if (!(ctx instanceof HelixActivity)) return;
        final HelixActivity helix = (HelixActivity) ctx;
        // Window flag changes are UI-thread only.
        helix.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                helix.applyKeepScreenOn();
            }
        });
    }

    /**
     * True when Android will never turn the panel off on its own, so Display Sleep
     * must darken it itself: kiosk mode is on, "Stay awake" covers the power source
     * the tablet is plugged into, or the screen timeout is set to never. Read at
     * every sleep entry so a settings change takes effect without a restart.
     */
    public static boolean hostNeverSleeps() {
        final android.content.Context ctx = SDLActivity.getContext();
        if (ctx == null) return false;
        final String reason = neverSleepsReason(isKioskMode(ctx), stayOnWhilePluggedSources(ctx),
                pluggedSources(ctx), screenOffTimeoutMs(ctx));
        if (!java.util.Objects.equals(reason, sNeverSleepsReason)) {
            sNeverSleepsReason = reason;
            Log.i("HelixScreen", reason != null
                    ? "DisplaySleep: Android never sleeps the panel (" + reason + ")"
                    : "DisplaySleep: Android sleeps the panel on its timeout");
        }
        return reason != null;
    }

    /** The last reason hostNeverSleeps() logged, so a recheck while asleep logs only changes. */
    private static String sNeverSleepsReason;

    /** A screen timeout this long is Android's "never". */
    static final long NEVER_SCREEN_OFF_TIMEOUT_MS = 24L * 60 * 60 * 1000;

    /**
     * Why Android will never turn the panel off, or null when it will.
     *
     * @param stayOnSources Settings.Global.STAY_ON_WHILE_PLUGGED_IN: a mask of
     *                      BatteryManager.BATTERY_PLUGGED_* sources
     * @param pluggedSources the source powering the tablet now, 0 on battery
     * @param screenOffTimeoutMs Settings.System.SCREEN_OFF_TIMEOUT, negative if unknown
     */
    static String neverSleepsReason(boolean kiosk, int stayOnSources, int pluggedSources,
                                    long screenOffTimeoutMs) {
        if (kiosk) return "kiosk mode";
        if ((stayOnSources & pluggedSources) != 0) return "stay awake while plugged in";
        if (screenOffTimeoutMs >= NEVER_SCREEN_OFF_TIMEOUT_MS) return "screen timeout never";
        return null;
    }

    /** True when kiosk mode is on: the KioskHome alias is enabled. */
    private static boolean isKioskMode(android.content.Context ctx) {
        try {
            return ctx.getPackageManager().getComponentEnabledSetting(
                    new android.content.ComponentName(ctx, "org.helixscreen.app.KioskHome"))
                    == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
        } catch (RuntimeException e) {
            Log.w("HelixScreen", "isKioskMode failed", e);
            return false;
        }
    }

    private static int stayOnWhilePluggedSources(android.content.Context ctx) {
        return android.provider.Settings.Global.getInt(ctx.getContentResolver(),
                android.provider.Settings.Global.STAY_ON_WHILE_PLUGGED_IN, 0);
    }

    /** The BATTERY_PLUGGED_* source powering the tablet, from the sticky battery broadcast. */
    private static int pluggedSources(android.content.Context ctx) {
        try {
            final Intent battery = ctx.registerReceiver(null,
                    new android.content.IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            return battery == null ? 0
                    : battery.getIntExtra(android.os.BatteryManager.EXTRA_PLUGGED, 0);
        } catch (RuntimeException e) {
            Log.w("HelixScreen", "battery state unreadable", e);
            return 0;
        }
    }

    private static long screenOffTimeoutMs(android.content.Context ctx) {
        return android.provider.Settings.System.getLong(ctx.getContentResolver(),
                android.provider.Settings.System.SCREEN_OFF_TIMEOUT, -1L);
    }

    /**
     * Drop the window brightness override to its minimum (true) or restore the
     * system brightness (false). Used by a sleep on a panel Android keeps on, where
     * touch keeps working.
     */
    public static void setWindowDim(final boolean dim) {
        sWindowDim = dim;

        final android.content.Context ctx = SDLActivity.getContext();
        if (!(ctx instanceof HelixActivity)) return;
        final HelixActivity helix = (HelixActivity) ctx;
        helix.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                helix.applyWindowDim();
            }
        });
    }

    /** Give the window the system brightness back if a sleep dimmed it. UI thread only. */
    private void endWindowDim() {
        if (!sWindowDim) return;
        sWindowDim = false;
        applyWindowDim();
    }

    /** Push {@link #sWindowDim} onto the window. UI thread only. */
    private void applyWindowDim() {
        Window window = getWindow();
        if (window == null) return;
        WindowManager.LayoutParams lp = window.getAttributes();
        lp.screenBrightness = sWindowDim
                ? DIM_BRIGHTNESS
                : WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE;
        window.setAttributes(lp);
    }

    /**
     * Number of times the user got this window back. Read from native code to wake
     * the display without a touch event. See {@link #sWakeSeq}.
     */
    public static int getWakeSeq() {
        return sWakeSeq;
    }

    /**
     * True while the activity is started and its surface is ready, so a frozen main
     * loop is a freeze the user sees. Window focus is left out: SDL waits for it
     * before it resumes the loop, and a focus that never comes is such a freeze.
     * Split screen is the exception: the other half may hold the focus for as long as
     * the user works there, with the loop parked until they tap this one.
     */
    public static boolean isOnScreen() {
        return mIsResumedCalled && mSurface != null && mSurface.mIsSurfaceReady
                && (mHasFocus || !inMultiWindow());
    }

    private static boolean inMultiWindow() {
        final SDLActivity activity = mSingleton;
        return activity != null && activity.isInMultiWindowMode();
    }

    /** One line for a freeze report: what Android and SDL each think of the window. */
    public static String describeWindowState() {
        return "started=" + mIsResumedCalled
                + " focus=" + mHasFocus
                + " multiwindow=" + inMultiWindow()
                + " surface=" + (mSurface != null && mSurface.mIsSurfaceReady)
                + " sdl=" + mCurrentNativeState + "->" + mNextNativeState
                + " wakes=" + sWakeSeq;
    }

    /** Push {@link #sKeepScreenOn} onto the window. UI thread only. */
    private void applyKeepScreenOn() {
        Window window = getWindow();
        if (window == null) return;
        if (sKeepScreenOn) {
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        } else {
            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        }
    }

    /**
     * Set the window background color to match the active theme.
     * Called from native code via JNI whenever the theme changes so the
     * area behind transparent system bars matches the app's screen_bg.
     *
     * @param argb  0xAARRGGBB color value (alpha typically 0xFF)
     */
    public static void setWindowBackgroundColor(final int argb) {
        final SDLActivity activity = (SDLActivity) SDLActivity.getContext();
        if (activity == null) return;

        // ITU-R BT.709 relative luminance — decides whether system-bar icons
        // should be dark (light bg) or light (dark bg).
        int r = (argb >> 16) & 0xFF;
        int g = (argb >> 8) & 0xFF;
        int b = argb & 0xFF;
        double lum = (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255.0;
        sLightAppearance = lum > 0.5;

        activity.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                activity.getWindow().getDecorView()
                        .setBackgroundColor(argb);
                if (activity instanceof HelixActivity) {
                    ((HelixActivity) activity).applySystemUi();
                }
            }
        });
    }

    /**
     * Package name of whatever installed this app ("com.android.vending" for Play),
     * or "" when Android reports none, which is normal for an APK sideloaded
     * through adb or a file manager. Native code picks the update destination
     * from this.
     */
    @SuppressWarnings("deprecation")
    public static String getInstallerPackage() {
        try {
            Context ctx = SDLActivity.getContext();
            if (ctx == null) return "";
            PackageManager pm = ctx.getPackageManager();
            String pkg = ctx.getPackageName();
            String installer;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                installer = pm.getInstallSourceInfo(pkg).getInstallingPackageName();
            } else {
                installer = pm.getInstallerPackageName(pkg);
            }
            return installer != null ? installer : "";
        } catch (Exception e) {
            Log.w("HelixInstaller", "Installer lookup failed: " + errorText(e));
            return "";
        }
    }

    // =========================================================================
    // JNI Play update bridge, called from native update checker and About panel
    // =========================================================================

    private static final int PLAY_UPDATE_REQUEST_CODE = 0x4855;

    /** True when Play reports an update this install can take now. */
    private static boolean playOffersUpdate(AppUpdateInfo info) {
        int availability = info.updateAvailability();
        return availability == UpdateAvailability.UPDATE_AVAILABLE
                || availability == UpdateAvailability.DEVELOPER_TRIGGERED_UPDATE_IN_PROGRESS;
    }

    /**
     * Ask Google Play whether it will serve this device an update. Blocks for up
     * to timeoutSec, so native code calls it from its update-checker worker
     * thread; Tasks.await refuses to run on the main thread.
     *
     * @return the available versionCode, 0 when Play has no update for this
     *         device, or -1 when Play could not be asked
     */
    public static long queryPlayUpdate(int timeoutSec) {
        try {
            Context ctx = SDLActivity.getContext();
            if (ctx == null) {
                Log.i("HelixPlayUpdate", "No context for the Play query");
                return -1;
            }
            AppUpdateManager manager = AppUpdateManagerFactory.create(ctx);
            AppUpdateInfo info =
                    Tasks.await(manager.getAppUpdateInfo(), timeoutSec, TimeUnit.SECONDS);
            Log.i("HelixPlayUpdate", "Play availability " + info.updateAvailability()
                    + ", versionCode " + info.availableVersionCode());
            return playOffersUpdate(info) ? info.availableVersionCode() : 0;
        } catch (Exception e) {
            Log.i("HelixPlayUpdate", "Play query failed: " + errorText(e));
            return -1;
        }
    }

    /**
     * Start Play's immediate in-app update flow. Play runs the download, install
     * and restart in its own full-screen UI, so nothing here has to track
     * progress or finish the install. When Play cannot start the flow, the Play
     * listing opens instead (marketUrl, or webUrl when no app handles it).
     *
     * @return false when there is no activity to start anything from
     */
    public static boolean startPlayUpdate(final String marketUrl, final String webUrl) {
        final Context ctx = SDLActivity.getContext();
        if (!(ctx instanceof HelixActivity)) return false;
        final HelixActivity helix = (HelixActivity) ctx;
        helix.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                final AppUpdateManager manager = AppUpdateManagerFactory.create(helix);
                manager.getAppUpdateInfo()
                        .addOnSuccessListener(info -> {
                            try {
                                if (playOffersUpdate(info)
                                        && info.isUpdateTypeAllowed(AppUpdateType.IMMEDIATE)
                                        && manager.startUpdateFlowForResult(info, helix,
                                                AppUpdateOptions.defaultOptions(
                                                        AppUpdateType.IMMEDIATE),
                                                PLAY_UPDATE_REQUEST_CODE)) {
                                    return;
                                }
                                Log.i("HelixPlayUpdate", "Play update flow unavailable"
                                        + " (availability " + info.updateAvailability() + ")");
                            } catch (Exception e) {
                                Log.i("HelixPlayUpdate", "Play update flow failed: " + errorText(e));
                            }
                            openPlayListing(helix, marketUrl, webUrl);
                        })
                        .addOnFailureListener(e -> {
                            Log.i("HelixPlayUpdate", "Play query failed: " + errorText(e));
                            openPlayListing(helix, marketUrl, webUrl);
                        });
            }
        });
        return true;
    }

    private static void openPlayListing(Context ctx, String marketUrl, String webUrl) {
        try {
            ctx.startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(marketUrl)));
        } catch (ActivityNotFoundException e) {
            try {
                ctx.startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(webUrl)));
            } catch (ActivityNotFoundException e2) {
                Log.w("HelixPlayUpdate", "No app opens the Play listing");
            }
        }
    }

    // =========================================================================
    // JNI HTTPS bridge — called from native crash reporter
    // =========================================================================

    /**
     * Describe a failure for the "0\nERROR" transport-failure contract.
     * getMessage() is null on several common IOExceptions, and "HTTP 0: null"
     * tells the reader nothing; the exception type at least names the failure.
     */
    private static String errorText(Exception e) {
        String msg = e.getMessage();
        return (msg != null && !msg.isEmpty()) ? msg : e.getClass().getName();
    }

    /**
     * Read a response body for a status code that has already been obtained.
     *
     * getErrorStream() returns null whenever an error response carries no body,
     * and getInputStream() throws for most 4xx/5xx. Either one reaching the
     * caller collapses a real status code into the "0" transport-failure path,
     * so a rejected API key (401/403) and an oversized payload (413) become
     * indistinguishable from having no network at all. Every body-read failure
     * is absorbed here and reported as an empty body, leaving the status intact.
     *
     * @param conn      Connection whose response has already been read
     * @param status    Status code from conn.getResponseCode()
     * @param maxBytes  Largest body read
     * @return          Response body, "" when there is none to read, or null when
     *                  its Content-Length or its bytes pass maxBytes
     */
    private static String readResponseBody(HttpURLConnection conn, int status, int maxBytes) {
        if (conn.getContentLengthLong() > maxBytes) {
            return null;
        }
        InputStream in = null;
        try {
            in = (status >= 200 && status < 400) ? conn.getInputStream() : conn.getErrorStream();
        } catch (Exception e) {
            Log.w("HelixHTTPS", "no response stream for status " + status + ": " + e.getMessage());
        }
        if (in == null) {
            return "";
        }
        try (InputStream body = in) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] chunk = new byte[16384];
            int n;
            while ((n = body.read(chunk)) != -1) {
                if (n > maxBytes - out.size()) {
                    return null;
                }
                out.write(chunk, 0, n);
            }
            return new String(out.toByteArray(), StandardCharsets.UTF_8);
        } catch (Exception e) {
            Log.w("HelixHTTPS", "response body read failed: " + e.getMessage());
            return "";
        }
    }

    /**
     * Perform an HTTP(S) GET using Android's built-in TLS stack.
     * Called from native code via JNI when libhv lacks SSL support.
     *
     * @param url         Full URL (http:// or https://)
     * @param userAgent   User-Agent header value
     * @param accept      Accept header value (may be empty)
     * @param timeoutSec  Connection + read timeout in seconds
     * @param maxBytes    Largest body read; a larger one, declared or received, fails
     * @return            "STATUS_CODE\nRESPONSE_BODY" on success,
     *                    "0\nERROR_MESSAGE" on failure,
     *                    "-1\nERROR_MESSAGE" for a body over maxBytes
     */
    public static String httpsGet(String url, String userAgent, String accept, int timeoutSec,
                                  int maxBytes) {
        HttpURLConnection conn = null;
        try {
            conn = (HttpURLConnection) new URL(url).openConnection();
            conn.setRequestMethod("GET");
            conn.setConnectTimeout(timeoutSec * 1000);
            conn.setReadTimeout(timeoutSec * 1000);
            conn.setRequestProperty("User-Agent", userAgent);
            if (accept != null && !accept.isEmpty()) {
                conn.setRequestProperty("Accept", accept);
            }

            int status = conn.getResponseCode();
            String body = readResponseBody(conn, status, maxBytes);
            if (body == null) {
                Log.w("HelixHTTPS", "GET body over " + maxBytes + " bytes");
                return "-1\nresponse body over " + maxBytes + " bytes";
            }
            return status + "\n" + body;
        } catch (Exception e) {
            Log.w("HelixHTTPS", "GET failed: " + errorText(e));
            return "0\n" + errorText(e);
        } finally {
            if (conn != null) conn.disconnect();
        }
    }

    /** Aborts a request at its deadline by disconnecting it from outside. */
    private static final ScheduledExecutorService HTTP_DEADLINES =
            Executors.newSingleThreadScheduledExecutor(r -> {
                Thread t = new Thread(r, "HelixHttpDeadline");
                t.setDaemon(true);
                return t;
            });

    /**
     * HTTP(S) GET returning the raw response bytes, for binary bodies such as a
     * camera snapshot JPEG that cannot round-trip through a Java String.
     *
     * timeoutSec bounds the whole request. Connect and read timeouts apply per
     * phase and per read, so a disconnect scheduled at the deadline also stops a
     * slow handshake or a server trickling bytes.
     *
     * @return The body of a 2xx response no larger than maxBytes, or null on any
     *         other status, an oversized body, the deadline, or a failure
     */
    public static byte[] httpsGetBytes(String url, String userAgent, int timeoutSec,
                                       int maxBytes) {
        final long deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(timeoutSec);
        HttpURLConnection conn = null;
        ScheduledFuture<?> abort = null;
        try {
            conn = (HttpURLConnection) new URL(url).openConnection();
            abort = HTTP_DEADLINES.schedule(conn::disconnect, timeoutSec, TimeUnit.SECONDS);
            conn.setRequestMethod("GET");
            conn.setConnectTimeout(timeoutSec * 1000);
            conn.setReadTimeout(timeoutSec * 1000);
            conn.setRequestProperty("User-Agent", userAgent);

            int status = conn.getResponseCode();
            if (status < 200 || status >= 300) {
                Log.w("HelixHTTPS", "GET bytes answered " + status);
                return null;
            }
            if (conn.getContentLengthLong() > maxBytes) {
                Log.w("HelixHTTPS", "GET bytes body over " + maxBytes + " bytes");
                return null;
            }
            try (InputStream in = conn.getInputStream()) {
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                byte[] chunk = new byte[16384];
                int n;
                while ((n = in.read(chunk)) != -1) {
                    if (out.size() + n > maxBytes) {
                        Log.w("HelixHTTPS", "GET bytes body over " + maxBytes + " bytes");
                        return null;
                    }
                    if (System.nanoTime() > deadline) {
                        Log.w("HelixHTTPS", "GET bytes passed its " + timeoutSec + "s deadline");
                        return null;
                    }
                    out.write(chunk, 0, n);
                }
                return out.toByteArray();
            }
        } catch (Exception | OutOfMemoryError e) {
            Log.w("HelixHTTPS", "GET bytes failed: " + e);
            return null;
        } finally {
            if (abort != null) abort.cancel(false);
            if (conn != null) conn.disconnect();
        }
    }

    /**
     * HTTPS POST with a raw binary body, so gzip-compressed payloads survive.
     * Called from native code via JNI because libhv lacks SSL support here.
     *
     * @return "STATUS_CODE\nRESPONSE_BODY" on success, "0\nERROR_MESSAGE" on failure
     */
    public static String httpsPostBinary(String url, byte[] body, String contentType,
                                         String contentEncoding, String userAgent,
                                         String apiKey, int timeoutSec) {
        HttpURLConnection conn = null;
        try {
            conn = (HttpURLConnection) new URL(url).openConnection();
            conn.setRequestMethod("POST");
            conn.setDoOutput(true);
            conn.setConnectTimeout(timeoutSec * 1000);
            conn.setReadTimeout(timeoutSec * 1000);
            conn.setRequestProperty("Content-Type", contentType);
            if (contentEncoding != null && !contentEncoding.isEmpty())
                conn.setRequestProperty("Content-Encoding", contentEncoding);
            conn.setRequestProperty("User-Agent", userAgent);
            conn.setRequestProperty("X-API-Key", apiKey);
            conn.setFixedLengthStreamingMode(body.length);
            try (OutputStream os = conn.getOutputStream()) {
                os.write(body);
            }
            int status = conn.getResponseCode();
            String reply = readResponseBody(conn, status, Integer.MAX_VALUE);
            return status + "\n" + (reply == null ? "" : reply);
        } catch (Exception e) {
            Log.w("HelixHTTPS", "POST binary failed: " + errorText(e));
            return "0\n" + errorText(e);
        } finally {
            if (conn != null) conn.disconnect();
        }
    }
}
