package com.ziran.modules;

import android.Manifest;
import android.app.Activity;
import android.app.Fragment;
import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import java.util.concurrent.atomic.AtomicReference;

/** Permission UI is requested only by an explicit record command. */
public final class MicrophonePermission {
    private final AtomicReference<Activity> window;
    private final Handler main = new Handler(Looper.getMainLooper());
    private volatile String state = "idle";
    private volatile boolean closed;
    private Request fragment;
    public MicrophonePermission(Context context, AtomicReference<Activity> window) {
        this.window = window;
    }
    public String call(String input) {
        Activity activity = window.get();
        if (closed || activity == null)
            return "{\"error\":\"permission\"}";
        if (Build.VERSION.SDK_INT < 23
            || activity.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                == PackageManager.PERMISSION_GRANTED)
            return "{\"granted\":true}";
        if (state.equals("idle")) {
            state = "pending";
            main.post(() -> {
                if (closed || window.get() != activity || activity.isFinishing()
                    || activity.isDestroyed()) {
                    state = "denied";
                    return;
                }
                try {
                    fragment = new Request();
                    fragment.owner = this;
                    activity.getFragmentManager()
                        .beginTransaction()
                        .add(fragment, "ziran-microphone-permission")
                        .commitAllowingStateLoss();
                } catch (RuntimeException ex) {
                    state = "denied";
                }
            });
        }
        return state.equals("pending") ? "{\"pending\":true}"
                                       : "{\"error\":\"permission\"}";
    }
    public void close() {
        closed = true;
        main.post(() -> {
            if (fragment != null) {
                fragment.owner = null;
                if (fragment.isAdded())
                    fragment.getFragmentManager()
                        .beginTransaction()
                        .remove(fragment)
                        .commitAllowingStateLoss();
                fragment = null;
            }
        });
    }
    public static final class Request extends Fragment {
        MicrophonePermission owner;
        boolean asked;
        @Override
        public void onStart() {
            super.onStart();
            if (owner == null || asked)
                return;
            asked = true;
            requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, 713);
        }
        @Override
        public void onRequestPermissionsResult(
            int code, String[] permissions, int[] grants) {
            if (owner != null) {
                owner.state =
                    grants.length > 0 && grants[0] == PackageManager.PERMISSION_GRANTED
                    ? "granted"
                    : "denied";
                owner.fragment = null;
            }
            if (isAdded())
                getFragmentManager()
                    .beginTransaction()
                    .remove(this)
                    .commitAllowingStateLoss();
        }
    }
}
