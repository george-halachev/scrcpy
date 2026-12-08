package com.genymobile.scrcpy.audio;

import com.genymobile.scrcpy.util.Ln;

import android.media.MediaCodec;

import java.nio.ByteBuffer;

/**
 * Wrap an {@link AudioCapture} to stop capturing while paused (the device then plays its audio normally).
 * <p>
 * While paused, {@link #read(ByteBuffer, MediaCodec.BufferInfo)} blocks, so nothing is encoded nor sent.
 */
public final class PausableAudioCapture implements AudioCapture {

    private final AudioCapture capture;

    private boolean paused;
    private boolean started; // the wrapped capture is started

    public PausableAudioCapture(AudioCapture capture, boolean paused) {
        this.capture = capture;
        this.paused = paused;
    }

    public synchronized void setPaused(boolean paused) {
        if (this.paused != paused) {
            this.paused = paused;
            Ln.i(paused ? "Audio paused" : "Audio resumed");
            notifyAll();
        }
    }

    @Override
    public void checkCompatibility() throws AudioCaptureException {
        capture.checkCompatibility();
    }

    @Override
    public synchronized void start() throws AudioCaptureException {
        if (!paused) {
            capture.start();
            started = true;
        }
    }

    @Override
    public synchronized void stop() {
        if (started) {
            capture.stop();
            started = false;
        }
    }

    @Override
    public int read(ByteBuffer outDirectBuffer, MediaCodec.BufferInfo outBufferInfo) {
        synchronized (this) {
            try {
                while (paused) {
                    if (started) {
                        capture.stop();
                        started = false;
                    }
                    wait();
                }
                if (!started) {
                    capture.start();
                    started = true;
                }
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return -1;
            } catch (AudioCaptureException e) {
                Ln.e("Could not restart the audio capture", e);
                return -1;
            }
        }
        return capture.read(outDirectBuffer, outBufferInfo);
    }
}
