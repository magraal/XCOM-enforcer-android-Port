package com.xcom.enforcer;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.view.MotionEvent;
import android.view.WindowManager;

import java.io.File;
import java.io.FileOutputStream;
import java.io.FileWriter;
import java.io.InputStream;
import java.io.OutputStream;

/** Thin NativeActivity host (the game itself is fully native C++17). */
public class MainActivity extends android.app.NativeActivity {

    private static final int REQ_SAF_FOLDER = 4242;
    private static final String PREFS = "xcom_enforcer_prefs";
    private static final String KEY_TREE_URI = "tree_uri";
    private volatile boolean safPickerOpen = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        try {
            System.loadLibrary("xcomenforcer");
        } catch (UnsatisfiedLinkError e) {
            android.util.Log.e("MainActivity", "Failed to load native library", e);
            try {
                android.widget.Toast.makeText(this,
                        "Failed to load native library: " + e.getMessage(),
                        android.widget.Toast.LENGTH_LONG).show();
            } catch (Exception ignored) {
            }
            finish();
            return;
        }
        super.onCreate(savedInstanceState);
        ensureStoragePermission();
        applyPreferredRefreshRate();
        if (!hasValidGameFiles()) {
            launchSafPicker();
        }
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent ev) {
        if (!hasValidGameFiles() && !safPickerOpen && ev.getAction() == MotionEvent.ACTION_DOWN) {
            safPickerOpen = true;
            launchSafPicker();
            return true;
        }
        return super.dispatchTouchEvent(ev);
    }

    private void ensureStoragePermission() {
        if (android.os.Build.VERSION.SDK_INT >= 30) {
            // Android 11+: need MANAGE_EXTERNAL_STORAGE to read arbitrary files.
            if (!android.os.Environment.isExternalStorageManager()) {
                try {
                    Intent intent = new Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
                    intent.setData(android.net.Uri.parse("package:" + getPackageName()));
                    startActivityForResult(intent, 9999);
                } catch (Exception e) {
                    Intent intent = new Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
                    startActivityForResult(intent, 9999);
                }
            }
        } else if (android.os.Build.VERSION.SDK_INT >= 23) {
            if (checkSelfPermission(android.Manifest.permission.READ_EXTERNAL_STORAGE)
                    != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                requestPermissions(new String[]{android.Manifest.permission.READ_EXTERNAL_STORAGE}, 9998);
            }
        }
    }

    /** Called from native code to open the SAF folder picker on demand. */
    public void requestFolderPicker() {
        runOnUiThread(() -> {
            if (safPickerOpen) return;
            safPickerOpen = true;
            launchSafPicker();
        });
    }

    /** Persisted SAF tree URI (may be null). */
    public String getSavedTreeUri() {
        SharedPreferences sp = getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        return sp.getString(KEY_TREE_URI, null);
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
                WindowManager.LayoutParams lp = getWindow().getAttributes();
                lp.preferredDisplayModeId = bestId;
                getWindow().setAttributes(lp);
            }
        } catch (Exception ignored) {
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    private boolean hasValidGameFiles() {
        File ext = getExternalFilesDir(null);
        String[] candidates = new String[] {
            "/sdcard/XCOMEnforcer",
            "/sdcard/xcom_enforcer",
            "/sdcard/Download",
            "/sdcard/Downloads",
            "/sdcard/Android/data/com.xcom.enforcer/files/XCOMEnforcer",
            "/sdcard/Android/data/com.xcom.enforcer/files",
            ext != null ? ext.getPath() : null,
            ext != null ? ext.getPath() + "/XCOMEnforcer" : null
        };
        for (String c : candidates) {
            if (c == null) continue;
            File root = new File(c);
            if (hasMapFiles(root, 6)) return true;
            File system = new File(root, "System");
            if (system.isDirectory()) return true;
        }
        return false;
    }

    private boolean hasMapFiles(File root, int depth) {
        if (root == null || !root.isDirectory() || depth < 0) return false;
        File[] files = root.listFiles();
        if (files == null) return false;
        for (File f : files) {
            if (f.isDirectory()) {
                if (hasMapFiles(f, depth - 1)) return true;
            } else {
                String name = f.getName().toLowerCase();
                if (name.endsWith(".xcm") || name.endsWith(".unr")) return true;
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
            String saved = getSavedTreeUri();
            if (saved != null) {
                try {
                    intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, Uri.parse(saved));
                } catch (Exception ignored) {
                }
            }
            startActivityForResult(intent, REQ_SAF_FOLDER);
        } catch (Exception ignored) {
            safPickerOpen = false;
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == 9998) {
            recreate();
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == 9999) {
            // Returned from MANAGE_EXTERNAL_STORAGE settings page.
            recreate();
            return;
        }
        safPickerOpen = false;
        if (requestCode == REQ_SAF_FOLDER && resultCode == Activity.RESULT_OK && data != null) {
            Uri treeUri = data.getData();
            if (treeUri != null) {
                try {
                    getContentResolver().takePersistableUriPermission(
                            treeUri,
                            Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
                } catch (Exception ignored) {
                }
                // Persist in SharedPreferences.
                try {
                    getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                            .edit().putString(KEY_TREE_URI, treeUri.toString()).apply();
                } catch (Exception ignored) {
                }
                // Persist to a text file native code can read.
                try {
                    File ext = getExternalFilesDir(null);
                    if (ext != null) {
                        File hint = new File(ext, "saf_tree_uri.txt");
                        FileWriter w = new FileWriter(hint);
                        w.write(treeUri.toString());
                        w.close();
                        File sel = new File(ext, "selected_folder.txt");
                        FileWriter w2 = new FileWriter(sel);
                        w2.write(treeUri.toString());
                        w2.close();
                    }
                } catch (Exception ignored) {
                }
                try {
                    File ext = getExternalFilesDir(null);
                    if (ext != null) {
                        File dest = new File(ext, "XCOMEnforcer");
                        dest.mkdirs();
                        new Thread(() -> {
                            try {
                                copyTree(treeUri, dest);
                            } catch (Exception ignored) {
                            }
                            runOnUiThread(() -> recreate());
                        }).start();
                        return;
                    }
                } catch (Exception ignored) {
                }
                recreate();
            }
        }
    }

    private void copyTree(Uri treeUri, File destDir) {
        destDir.mkdirs();
        copyChildren(treeUri, DocumentsContract.getTreeDocumentId(treeUri), destDir, treeUri);
    }

    private void copyChildren(Uri treeUri, String parentDocId, File destDir, Uri rootTreeUri) {
        Uri childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, parentDocId);
        Cursor c = getContentResolver().query(childrenUri,
                new String[] {
                        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                        DocumentsContract.Document.COLUMN_MIME_TYPE
                }, null, null, null);
        if (c == null) return;
        while (c.moveToNext()) {
            String docId = c.getString(0);
            String name = c.getString(1);
            String mime = c.getString(2);
            if (name == null) name = "file";
            Uri docUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, docId);
            if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                File sub = new File(destDir, name);
                sub.mkdirs();
                copyChildren(treeUri, docId, sub, rootTreeUri);
            } else {
                copyFile(docUri, new File(destDir, name));
            }
        }
        c.close();
    }

    private void copyFile(Uri src, File dest) {
        try (InputStream in = getContentResolver().openInputStream(src);
             OutputStream out = new FileOutputStream(dest)) {
            byte[] buf = new byte[8192];
            int n;
            while (in != null && (n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
        } catch (Exception ignored) {
        }
    }

}
