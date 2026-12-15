package com.xcom.enforcer;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.view.WindowManager;

import java.io.File;

/**
 * Thin NativeActivity host (the game itself is fully native C++17).
 *
 * Responsibilities kept in Java because they need framework APIs:
 *  - Preferred display refresh rate = device maximum (uncapped FPS).
 *  - SAF folder picker on first launch when no valid game files were
 *    auto-detected in /sdcard/XCOMEnforcer or app external storage.
 *  - Autodetection that bypasses the picker entirely for Limrun/ADB
 *    pushed installs (valid Maps/System folders already present).
 */
public class MainActivity extends android.app.NativeActivity {

    private static final int REQ_SAF_FOLDER = 4242;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        applyPreferredRefreshRate();
        if (!hasValidGameFiles()) {
            launchSafPicker();
        }
    }

    /** Request the highest supported refresh rate (120Hz/144Hz+). */
    private void applyPreferredRefreshRate() {
        try {
            android.view.Display display = getWindowManager().getDefaultDisplay();
            android.view.Display.Mode[] modes = display.getSupportedModes();
            int bestId = -1;
            float bestRate = 0f;
            for (android.view.Display.Mode m : modes) {
                float r = m.getRefreshRate();
                if (r > bestRate) {
                    bestRate = r;
                    bestId = m.getModeId();
                }
            }
            if (bestId >= 0) {
                // Public API (23+): request the highest refresh rate mode via
                // window layout params.
                WindowManager.LayoutParams lp = getWindow().getAttributes();
                lp.preferredDisplayModeId = bestId;
                getWindow().setAttributes(lp);
            }
        } catch (Exception ignored) {
            // Older devices: EGL swap interval 0 still keeps FPS uncapped.
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    private boolean hasValidGameFiles() {
        File ext = getExternalFilesDir(null);
        String[] candidates = new String[] {
            "/sdcard/XCOMEnforcer",
            "/sdcard/xcom_enforcer",
            "/sdcard/Android/data/com.xcom.enforcer/files/XCOMEnforcer",
            "/sdcard/Android/data/com.xcom.enforcer/files",
            ext != null ? ext.getPath() : null,
            ext != null ? ext.getPath() + "/XCOMEnforcer" : null
        };
        for (String c : candidates) {
            if (c == null) continue;
            File root = new File(c);
            File maps = new File(root, "Maps");
            File system = new File(root, "System");
            if (maps.isDirectory() || system.isDirectory()) {
                return true;
            }
        }
        return false;
    }

    private void launchSafPicker() {
        try {
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                    | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                    | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            startActivityForResult(intent, REQ_SAF_FOLDER);
        } catch (Exception ignored) {
            // No picker available (e.g. headless Limrun): native layer
            // will keep retrying autodetection on next launch.
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_SAF_FOLDER && resultCode == Activity.RESULT_OK && data != null) {
            Uri treeUri = data.getData();
            if (treeUri != null) {
                try {
                    getContentResolver().takePersistableUriPermission(
                            treeUri,
                            Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
                } catch (Exception ignored) {
                }
                // Persist a hint file so the user knows where files were
                // picked from; native autodetection covers common paths.
                try {
                    File ext = getExternalFilesDir(null);
                    if (ext != null) {
                        File hint = new File(ext, "saf_tree_uri.txt");
                        java.io.FileWriter w = new java.io.FileWriter(hint);
                        w.write(treeUri.toString());
                        w.close();
                    }
                } catch (Exception ignored) {
                }
                // Restart so native layer re-runs autodetection.
                recreate();
            }
        }
    }

    static {
        System.loadLibrary("xcomenforcer");
    }
}
