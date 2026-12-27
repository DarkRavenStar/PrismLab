// Platform/Android/EditorActivity.java
// The editor's Android activity (copied into the generated Gradle host by Tools/Android.py host):
// passes the intent extra "args" to main() as its command line (split by CommandLine.java: quote an argument that
// holds spaces), and with the extra "touchtest" injects a two-finger pinch and drag into the window so a headless
// emulator run can prove the touch mapping (Source/Editor/TouchGestures.cpp).
// Any app may start this activity with extras of its own, so both count only while USB debugging is on, or in a debug build.
// The editor is landscape only and turns between the two landscape sides with the device (sensorLandscape, also set on the
// activity in the generated AndroidManifest.xml).
package org.prismlab.editor;

import android.content.ClipData;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.pm.ApplicationInfo;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.InputDevice;
import android.view.Display;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import org.libsdl.app.SDLActivity;

public class EditorActivity extends SDLActivity {
    private static final String TAG = "PrismTouch";
    private static final int TOUCH_TEST_GESTURE_STEPS = 12;
    private static final long STEP_MILLIS = 40;
    private static final long START_DELAY_MILLIS = 9000;

    // True when the extras "args" and "touchtest" count: another app could otherwise make the editor write over its own files.
    private boolean acceptsTestExtras() {
        boolean isDebugBuild = (getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        return isDebugBuild || Settings.Global.getInt(getContentResolver(), Settings.Global.ADB_ENABLED, 0) == 1;
    }

    @Override
    protected String[] getArguments() {
        String args = acceptsTestExtras() ? getIntent().getStringExtra("args") : null;
        return args == null ? new String[0] : CommandLine.split(args);
    }

    // SDL asks for an orientation when the window is created (USER_LANDSCAPE for both landscape sides, which follows the
    // user's rotation lock); the editor keeps sensorLandscape instead.
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    @Override
    protected void onCreate(android.os.Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
        preferHighestRefreshRate();
        if (acceptsTestExtras() && getIntent().getBooleanExtra("touchtest", false)) {
            new Handler(Looper.getMainLooper()).postDelayed(new Runnable() {
                @Override
                public void run() {
                    runTouchTest();
                }
            }, START_DELAY_MILLIS);
        }
    }

    // The answer of the system's file picker. SDL passes the picked content:// URIs on, but keeps access to a picked folder
    // only: without this, a document in Open Recent, or one recovered from an autosave, cannot be read or saved any more once
    // the app was closed or the device restarted.
    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (resultCode == RESULT_OK && data != null) {
            keepAccess(data.getData(), data.getFlags());
            ClipData picked = data.getClipData();
            for (int i = 0; picked != null && i < picked.getItemCount(); i++) {
                keepAccess(picked.getItemAt(i).getUri(), data.getFlags());
            }
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    private void keepAccess(Uri uri, int resultFlags) {
        int access = resultFlags & (Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        boolean isPersistable = (resultFlags & Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION) != 0;
        if (uri == null || access == 0 || !isPersistable) {
            return;
        }
        try {
            getContentResolver().takePersistableUriPermission(uri, access);
        } catch (SecurityException e) {
            Log.w(TAG, "the access to a picked file ends with this run: " + e.getMessage());
        }
    }

    // Asks for the display mode with the highest refresh rate at the current resolution (a 120 Hz phone
    // otherwise stays at 60 Hz). Display.Mode needs API 23.
    private void preferHighestRefreshRate() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M) {
            return;
        }
        Display display = getWindowManager().getDefaultDisplay();
        Display.Mode current = display.getMode();
        Display.Mode best = current;
        for (Display.Mode mode : display.getSupportedModes()) {
            if (mode.getPhysicalWidth() == current.getPhysicalWidth() && mode.getPhysicalHeight() == current.getPhysicalHeight()
                && mode.getRefreshRate() > best.getRefreshRate()) {
                best = mode;
            }
        }
        WindowManager.LayoutParams params = getWindow().getAttributes();
        params.preferredDisplayModeId = best.getModeId();
        getWindow().setAttributes(params);
    }

    private MotionEvent event(long downTime, int action, int count, float x0, float y0, float x1, float y1) {
        MotionEvent.PointerProperties[] properties = new MotionEvent.PointerProperties[count];
        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[count];
        float[] xs = { x0, x1 };
        float[] ys = { y0, y1 };
        for (int i = 0; i < count; i++) {
            properties[i] = new MotionEvent.PointerProperties();
            properties[i].id = i;
            properties[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
            coords[i] = new MotionEvent.PointerCoords();
            coords[i].x = xs[i];
            coords[i].y = ys[i];
            coords[i].pressure = 1.0f;
            coords[i].size = 1.0f;
        }
        return MotionEvent.obtain(downTime, SystemClock.uptimeMillis(), action, count, properties, coords, 0, 0, 1.0f, 1.0f, 0, 0,
            InputDevice.SOURCE_TOUCHSCREEN, 0);
    }

    private void send(MotionEvent e) {
        getWindow().getDecorView().dispatchTouchEvent(e);
        e.recycle();
    }

    // Pinch out about the screen centre, then drag both fingers to the right; logs markers for Tools/Android.py.
    private void runTouchTest() {
        final DisplayMetrics metrics = getResources().getDisplayMetrics();
        final float cx = metrics.widthPixels * 0.5f;
        final float cy = metrics.heightPixels * 0.4f;
        final float gap = metrics.widthPixels * 0.06f;
        final float spread = metrics.widthPixels * 0.015f;
        final float drift = metrics.widthPixels * 0.012f;
        final long downTime = SystemClock.uptimeMillis();
        final Handler handler = new Handler(Looper.getMainLooper());
        final int[] step = { 0 };
        final int total = 2 + TOUCH_TEST_GESTURE_STEPS + TOUCH_TEST_GESTURE_STEPS + 2;
        Runnable runner = new Runnable() {
            @Override
            public void run() {
                int i = step[0]++;
                if (i == 0) {
                    Log.i(TAG, "touch test start");
                    send(event(downTime, MotionEvent.ACTION_DOWN, 1, cx - gap, cy, 0, 0));
                } else if (i == 1) {
                    send(event(downTime, MotionEvent.ACTION_POINTER_DOWN | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT), 2,
                        cx - gap, cy, cx + gap, cy));
                } else if (i < 2 + TOUCH_TEST_GESTURE_STEPS) {
                    float s = spread * (i - 1);
                    send(event(downTime, MotionEvent.ACTION_MOVE, 2, cx - gap - s, cy, cx + gap + s, cy));
                    if (i == 1 + TOUCH_TEST_GESTURE_STEPS) {
                        Log.i(TAG, "pinch end");
                    }
                } else if (i < 2 + TOUCH_TEST_GESTURE_STEPS + TOUCH_TEST_GESTURE_STEPS) {
                    float s = spread * TOUCH_TEST_GESTURE_STEPS;
                    float d = drift * (i - 1 - TOUCH_TEST_GESTURE_STEPS);
                    send(event(downTime, MotionEvent.ACTION_MOVE, 2, cx - gap - s + d, cy, cx + gap + s + d, cy));
                } else if (i == 2 + TOUCH_TEST_GESTURE_STEPS + TOUCH_TEST_GESTURE_STEPS) {
                    Log.i(TAG, "drag end");
                    send(event(downTime, MotionEvent.ACTION_POINTER_UP | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT), 2,
                        cx - gap, cy, cx + gap, cy));
                } else {
                    send(event(downTime, MotionEvent.ACTION_UP, 1, cx - gap, cy, 0, 0));
                    Log.i(TAG, "touch test done");
                    return;
                }
                if (step[0] < total) {
                    handler.postDelayed(this, STEP_MILLIS);
                }
            }
        };
        handler.post(runner);
    }
}
