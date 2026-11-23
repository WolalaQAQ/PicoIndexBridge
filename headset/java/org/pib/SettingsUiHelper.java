package org.pib;

import android.app.Activity;
import android.app.Application;
import android.content.res.Resources;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.drawable.BitmapDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.widget.ImageView;

import java.io.File;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.List;

/**
 * Lightweight dynamic UI helper loaded into com.picovr.settings via InMemoryDexClassLoader.
 *
 * When virtual Valve Index Knuckles are online (and physical PICO controllers are not),
 * dynamically swaps:
 *   - QuickSettingsActivity controller icons (this.k / this.l) -> Valve Index Knuckles
 *   - QuickSettingsActivity PowerView bars (this.f / this.g)   -> exact 0..100% battery + charging color
 *   - ControllerCV3Fragment1 controller icons (this.o / this.t) -> Valve Index Knuckles
 *
 * The moment virtual Knuckles disconnect (or physical PICO controllers connect), immediately
 * restores stock PICO 4 drawables and triggers stock status refresh.
 */
public final class SettingsUiHelper {
    private static final String TAG = "pib-settings-ui";

    // Native JNI method registered by libpib_settings.so:
    // out[0..1] = left/right virtual active (0/1)
    // out[2..3] = left/right exact battery % (0..100)
    // out[4..5] = left/right charging flag (0/1)
    // out[6..7] = left/right physical PICO connected (0/1)
    public static native boolean nativeReadLiveState(int[] out);

    private static volatile boolean sInstalled = false;
    private static String sIconDir = "";
    private static Handler sMainHandler;

    private static BitmapDrawable sDrwQsLeft;
    private static BitmapDrawable sDrwQsRight;
    private static BitmapDrawable sDrwSetLeftPaired;
    private static BitmapDrawable sDrwSetRightPaired;
    private static boolean sDrawablesLoaded = false;

    private static WeakReference<Activity> sResumedActivity = new WeakReference<>(null);
    private static boolean sAppliedQsLeft = false;
    private static boolean sAppliedQsRight = false;
    private static boolean sAppliedSetLeft = false;
    private static boolean sAppliedSetRight = false;

    private static final int[] sState = new int[8];

    private static final Runnable sRefreshRunnable = new Runnable() {
        @Override
        public void run() {
            Activity act = sResumedActivity.get();
            if (act == null || act.isFinishing() || act.isDestroyed()) {
                return;
            }
            applyToActivity(act);
            sMainHandler.postDelayed(this, 500L);
        }
    };

    private SettingsUiHelper() {}

    public static void install(Application app, String iconDir) {
        if (sInstalled || app == null) return;
        sInstalled = true;
        sIconDir = (iconDir != null) ? iconDir : "";
        sMainHandler = new Handler(Looper.getMainLooper());

        app.registerActivityLifecycleCallbacks(new Application.ActivityLifecycleCallbacks() {
            @Override public void onActivityCreated(Activity a, Bundle b) {}
            @Override public void onActivityStarted(Activity a) {}

            @Override
            public void onActivityResumed(Activity a) {
                sResumedActivity = new WeakReference<>(a);
                sMainHandler.removeCallbacks(sRefreshRunnable);
                // Run immediately + after QuickSettingsActivity.w() / ControllerCV3Fragment1.P() (100ms delay)
                sMainHandler.post(sRefreshRunnable);
                sMainHandler.postDelayed(new Runnable() {
                    @Override public void run() { applyToActivity(a); }
                }, 150L);
                sMainHandler.postDelayed(new Runnable() {
                    @Override public void run() { applyToActivity(a); }
                }, 350L);
            }

            @Override
            public void onActivityPaused(Activity a) {
                if (sResumedActivity.get() == a) {
                    sMainHandler.removeCallbacks(sRefreshRunnable);
                    sResumedActivity = new WeakReference<>(null);
                }
            }

            @Override public void onActivityStopped(Activity a) {}
            @Override public void onActivitySaveInstanceState(Activity a, Bundle b) {}
            @Override public void onActivityDestroyed(Activity a) {}
        });

        Log.i(TAG, "registered ActivityLifecycleCallbacks (iconDir=" + sIconDir + ")");
    }

    private static void ensureDrawablesLoaded(Resources res) {
        if (sDrawablesLoaded || res == null) return;
        sDrawablesLoaded = true;
        sDrwQsLeft = loadDrawable(res, "knuckles_qs_left.png");
        sDrwQsRight = loadDrawable(res, "knuckles_qs_right.png");
        sDrwSetLeftPaired = loadDrawable(res, "knuckles_set_left_paired.png");
        sDrwSetRightPaired = loadDrawable(res, "knuckles_set_right_paired.png");
    }

    private static BitmapDrawable loadDrawable(Resources res, String filename) {
        try {
            File f = new File(sIconDir, filename);
            if (!f.isFile()) return null;
            Bitmap bmp = BitmapFactory.decodeFile(f.getAbsolutePath());
            return (bmp != null) ? new BitmapDrawable(res, bmp) : null;
        } catch (Throwable t) {
            Log.w(TAG, "loadDrawable failed for " + filename + ": " + t);
            return null;
        }
    }

    private static void applyToActivity(Activity act) {
        try {
            if (act == null || act.isFinishing() || act.isDestroyed()) return;
            ensureDrawablesLoaded(act.getResources());
            nativeReadLiveState(sState);
            boolean vLeft  = sState[0] != 0;
            boolean vRight = sState[1] != 0;
            int pctLeft    = sState[2];
            int pctRight   = sState[3];
            boolean chgL   = sState[4] != 0;
            boolean chgR   = sState[5] != 0;

            String clsName = act.getClass().getName();
            if ("com.picovr.quicksettings.QuickSettingsActivity".equals(clsName)) {
                applyQuickSettings(act, vLeft, vRight, pctLeft, pctRight, chgL, chgR);
            } else {
                // Check if ControllerCV3Fragment1 is currently hosted inside this FragmentActivity
                applyControllerFragments(act, vLeft, vRight);
            }
        } catch (Throwable t) {
            Log.w(TAG, "applyToActivity error: " + t);
        }
    }

    private static void applyQuickSettings(
            Activity act,
            boolean vLeft, boolean vRight,
            int pctLeft, int pctRight,
            boolean chgL, boolean chgR) {
        // Trigger QuickSettingsActivity.D() when virtual online state flips so L/R badge & PowerView visibility update
        boolean stateFlipped = (vLeft != sAppliedQsLeft) || (vRight != sAppliedQsRight);
        if (stateFlipped) {
            invokeZeroArg(act, "D");
        }

        ImageView ivLeft  = getField(act, "k", ImageView.class);
        ImageView ivRight = getField(act, "l", ImageView.class);
        Object pvLeft     = getField(act, "f", Object.class);
        Object pvRight    = getField(act, "g", Object.class);

        if (vLeft) {
            if (ivLeft != null && sDrwQsLeft != null && ivLeft.getDrawable() != sDrwQsLeft) {
                ivLeft.setImageDrawable(sDrwQsLeft);
            }
            if (pvLeft != null) {
                invokePowerViewC(pvLeft, pctLeft, chgL);
            }
            sAppliedQsLeft = true;
        } else if (sAppliedQsLeft) {
            if (ivLeft != null) {
                int resId = getDrawableId(act, "phx_left_controller");
                if (resId != 0) ivLeft.setImageResource(resId);
            }
            sAppliedQsLeft = false;
        }

        if (vRight) {
            if (ivRight != null && sDrwQsRight != null && ivRight.getDrawable() != sDrwQsRight) {
                ivRight.setImageDrawable(sDrwQsRight);
            }
            if (pvRight != null) {
                invokePowerViewC(pvRight, pctRight, chgR);
            }
            sAppliedQsRight = true;
        } else if (sAppliedQsRight) {
            if (ivRight != null) {
                int resId = getDrawableId(act, "phx_right_controller");
                if (resId != 0) ivRight.setImageResource(resId);
            }
            sAppliedQsRight = false;
        }
    }

    private static void applyControllerFragments(Activity act, boolean vLeft, boolean vRight) {
        try {
            Method getFm = act.getClass().getMethod("getSupportFragmentManager");
            Object fm = getFm.invoke(act);
            if (fm == null) return;
            visitFragments(act, fm, vLeft, vRight);
        } catch (Throwable ignored) {
            // Activity is not a FragmentActivity
        }
    }

    private static void visitFragments(Activity act, Object fm, boolean vLeft, boolean vRight) {
        try {
            Method getFrags = fm.getClass().getMethod("getFragments");
            Object listObj = getFrags.invoke(fm);
            if (!(listObj instanceof List)) return;
            List<?> frags = (List<?>) listObj;
            for (Object f : frags) {
                if (f == null) continue;
                if ("com.picovr.fragments.ControllerCV3Fragment1".equals(f.getClass().getName())) {
                    applyControllerFragment(act, f, vLeft, vRight);
                }
                try {
                    Method getChildFm = f.getClass().getMethod("getChildFragmentManager");
                    Object cfm = getChildFm.invoke(f);
                    if (cfm != null) visitFragments(act, cfm, vLeft, vRight);
                } catch (Throwable ignored) {}
            }
        } catch (Throwable ignored) {}
    }

    private static void applyControllerFragment(Activity act, Object frag, boolean vLeft, boolean vRight) {
        boolean flipped = (vLeft != sAppliedSetLeft) || (vRight != sAppliedSetRight);
        if (flipped) {
            // Refresh connected/paired text & ControllerStateView FIRST, then override icons below
            invokeBoolBool(frag, "j0", false, false);
            invokeZeroArg(frag, "u0");
        }

        ImageView ivLeft  = getField(frag, "o", ImageView.class);
        ImageView ivRight = getField(frag, "t", ImageView.class);
        boolean physLeft  = sState[6] != 0;
        boolean physRight = sState[7] != 0;

        if (vLeft) {
            if (ivLeft != null && sDrwSetLeftPaired != null && ivLeft.getDrawable() != sDrwSetLeftPaired) {
                ivLeft.setImageDrawable(sDrwSetLeftPaired);
            }
            sAppliedSetLeft = true;
        } else if (sAppliedSetLeft) {
            if (ivLeft != null) {
                int resId = getDrawableId(act, physLeft ? "controller_left_paired" : "controller_left_unailable");
                if (resId != 0) ivLeft.setImageResource(resId);
            }
            sAppliedSetLeft = false;
        }

        if (vRight) {
            if (ivRight != null && sDrwSetRightPaired != null && ivRight.getDrawable() != sDrwSetRightPaired) {
                ivRight.setImageDrawable(sDrwSetRightPaired);
            }
            sAppliedSetRight = true;
        } else if (sAppliedSetRight) {
            if (ivRight != null) {
                int resId = getDrawableId(act, physRight ? "controller_right_paired" : "controller_right_unavailable");
                if (resId != 0) ivRight.setImageResource(resId);
            }
            sAppliedSetRight = false;
        }
    }

    private static void invokePowerViewC(Object pv, int pct, boolean charging) {
        try {
            // PowerView.c(int pct, boolean isCharging, boolean forceInvalidate, boolean useHmdPalette)
            // When charging==true, useHmdPalette==true activates green R.color.hmd_charging_color!
            Method m = pv.getClass().getMethod("c", int.class, boolean.class, boolean.class, boolean.class);
            m.invoke(pv, Math.max(0, Math.min(100, pct)), charging, Boolean.TRUE, charging);
        } catch (Throwable ignored) {}
    }

    private static void invokeZeroArg(Object target, String name) {
        try {
            Method m = target.getClass().getDeclaredMethod(name);
            m.setAccessible(true);
            m.invoke(target);
        } catch (Throwable ignored) {}
    }

    private static void invokeBoolBool(Object target, String name, boolean a, boolean b) {
        try {
            Method m = target.getClass().getDeclaredMethod(name, boolean.class, boolean.class);
            m.setAccessible(true);
            m.invoke(target, a, b);
        } catch (Throwable ignored) {}
    }

    @SuppressWarnings("unchecked")
    private static <T> T getField(Object obj, String fieldName, Class<T> type) {
        Class<?> c = obj.getClass();
        while (c != null && c != Object.class) {
            try {
                Field f = c.getDeclaredField(fieldName);
                f.setAccessible(true);
                Object v = f.get(obj);
                if (type.isInstance(v)) return (T) v;
                return null;
            } catch (NoSuchFieldException e) {
                c = c.getSuperclass();
            } catch (Throwable t) {
                return null;
            }
        }
        return null;
    }

    private static int getDrawableId(Activity act, String name) {
        return act.getResources().getIdentifier(name, "drawable", act.getPackageName());
    }
}
