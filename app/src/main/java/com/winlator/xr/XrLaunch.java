package com.winlator.xr;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;

import androidx.preference.PreferenceManager;

import com.winlator.XServerDisplayActivity;
import com.winlator.XrDisplayActivity;

/** Escolhe entre a tela 2D original e a activity imersiva (modo VR) ao abrir um programa ou atalho. */
public final class XrLaunch {
    public static final String PREF_XR_MODE = "xr_mode";

    private XrLaunch() {}

    public static boolean isXrMode(Context context) {
        return PreferenceManager.getDefaultSharedPreferences(context).getBoolean(PREF_XR_MODE, true);
    }

    public static Class<?> displayActivity(Context context) {
        return isXrMode(context) ? XrDisplayActivity.class : XServerDisplayActivity.class;
    }

    /** No modo VR segue o padrao de app hibrido do Horizon OS: nova tarefa e fecha o painel. */
    public static void start(Activity activity, Intent intent) {
        if (XrDisplayActivity.class.getName().equals(intent.getComponent().getClassName())) {
            intent.setAction(Intent.ACTION_MAIN);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            activity.startActivity(intent);
            activity.finishAndRemoveTask();
        }
        else activity.startActivity(intent);
    }
}
