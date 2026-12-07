package com.genymobile.scrcpy.video;

import android.media.MediaCodec;

public class CaptureControl {

    public static final int RESET_REASON_TERMINATED = 1;
    public static final int RESET_REASON_DISPLAY_PROPERTIES_CHANGED = 1 << 1;
    public static final int RESET_REASON_CLIENT_RESET = 1 << 2;
    public static final int RESET_REASON_CLIENT_RESIZED = 1 << 3;
    public static final int RESET_REASON_PAUSED = 1 << 4;

    private int reset = 0;

    // While paused, nothing is captured nor encoded (the client window is hidden)
    private boolean paused;

    // Current instance of MediaCodec to "interrupt" on reset
    private MediaCodec runningMediaCodec;

    public synchronized boolean isResetRequested() {
        return reset != 0;
    }

    public synchronized int consumeReset() {
        int value = reset;
        reset = 0;
        return value;
    }

    public synchronized void reset(int reason) {
        assert reason != 0;
        reset |= reason;
        notifyAll(); // wake up waitWhilePaused()
        if (runningMediaCodec != null) {
            try {
                runningMediaCodec.signalEndOfInputStream();
            } catch (IllegalStateException e) {
                // ignore
            }
        }
    }

    public synchronized boolean isPaused() {
        return paused;
    }

    public synchronized void setPaused(boolean paused) {
        if (this.paused == paused) {
            return;
        }
        if (paused) {
            this.paused = true;
            // Interrupt the current encoding, the capture and the encoder are stopped before waiting
            reset(RESET_REASON_PAUSED);
        } else {
            this.paused = false;
            notifyAll();
        }
    }

    /**
     * Block while paused, until resumed or until another reset is requested (for example on termination).
     */
    public synchronized void waitWhilePaused() throws InterruptedException {
        while (paused && reset == 0) {
            wait();
        }
    }

    public synchronized void setRunningMediaCodec(MediaCodec runningMediaCodec) {
        this.runningMediaCodec = runningMediaCodec;
    }
}
