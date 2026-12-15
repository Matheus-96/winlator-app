package com.winlator.xr;

import android.app.Activity;
import android.util.Log;

import com.winlator.renderer.GPUImage;
import com.winlator.renderer.Texture;
import com.winlator.xserver.Drawable;
import com.winlator.xserver.Window;
import com.winlator.xserver.XLock;
import com.winlator.xserver.XServer;

/**
 * Ponte OpenXR do CoC Standalone (fase Q2). A sessao OpenXR roda numa thread nativa;
 * esta classe so escolhe a janela do Wine cuja imagem (AHardwareBuffer do Vortek) vai para os olhos.
 */
public class XrBridge {
    private static final String TAG = "CocXR";

    static {
        System.loadLibrary("xrbridge");
    }

    private final XServer xServer;
    private volatile boolean running = true;
    private final Thread poller;
    private long currentBuffer = 0;

    // Melhor janela encontrada na varredura atual
    private long bestBuffer;
    private int bestW, bestH, bestArea;

    private XrBridge(Activity activity, XServer xServer) {
        this.xServer = xServer;
        nativeStart(activity);
        poller = new Thread(this::pollLoop, "CocXR-poll");
        poller.start();
    }

    public static XrBridge start(Activity activity, XServer xServer) {
        Log.i(TAG, "XrBridge.start");
        return new XrBridge(activity, xServer);
    }

    public void stop() {
        running = false;
        poller.interrupt();
        try { poller.join(1000); } catch (InterruptedException ignored) {}
        nativeStop();
    }

    private void pollLoop() {
        while (running) {
            try {
                try (XLock lock = xServer.lock(XServer.Lockable.WINDOW_MANAGER, XServer.Lockable.DRAWABLE_MANAGER)) {
                    bestBuffer = 0;
                    bestW = bestH = bestArea = 0;
                    scan(xServer.windowManager.rootWindow);
                    if (bestBuffer != currentBuffer) {
                        Log.i(TAG, "janela escolhida: " + bestW + "x" + bestH + " buffer=" + Long.toHexString(bestBuffer));
                        nativeSetWindowBuffer(bestBuffer, bestW, bestH);
                        currentBuffer = bestBuffer;
                    }
                }
                Thread.sleep(250);
            }
            catch (InterruptedException e) {
                break;
            }
            catch (Exception e) {
                Log.e(TAG, "pollLoop", e);
            }
        }
    }

    private void scan(Window window) {
        if (window != xServer.windowManager.rootWindow && window.attributes.isViewable()) {
            Drawable content = window.getContent();
            Texture texture = content != null ? content.getTexture() : null;
            if (texture instanceof GPUImage) {
                long ptr = ((GPUImage)texture).getHardwareBufferPtr();
                int area = content.width * content.height;
                if (ptr != 0 && area > bestArea) {
                    bestBuffer = ptr;
                    bestW = content.width;
                    bestH = content.height;
                    bestArea = area;
                }
            }
        }
        for (Window child : window.getChildren()) scan(child);
    }

    private static native void nativeStart(Activity activity);

    private static native void nativeStop();

    private static native void nativeSetWindowBuffer(long hardwareBufferPtr, int width, int height);
}
