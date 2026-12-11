// SPDX-License-Identifier: GPL-2.0-or-later
package org.retroden.playroom.tv;

import android.media.MediaCodec;
import android.media.MediaFormat;
import android.os.Build;
import android.view.Surface;

import java.nio.ByteBuffer;

/** Shows the H.264 stream on a surface, each picture as soon as it is decoded. */
final class VideoPlayer {
    interface Listener {
        void onPicture();
        void onError(String why);
    }

    private final Surface surface;
    private final Listener listener;
    private MediaCodec codec;
    private Thread output;
    private volatile boolean running;
    private int width, height;
    private boolean waitingKey = true;

    VideoPlayer(Surface surface, Listener listener) {
        this.surface = surface;
        this.listener = listener;
    }

    /** The stream starts, or changes size. */
    synchronized void start(int width, int height) {
        stop();
        this.width = width;
        this.height = height;
        waitingKey = true;
        try {
            MediaFormat format = MediaFormat.createVideoFormat("video/avc", width, height);
            if (Build.VERSION.SDK_INT >= 30) {
                format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
            }
            format.setInteger(MediaFormat.KEY_PRIORITY, 0);
            format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, width * height * 3 / 2);
            codec = MediaCodec.createDecoderByType("video/avc");
            codec.configure(format, surface, null, 0);
            codec.start();
        } catch (Exception e) {
            codec = null;
            listener.onError("no video decoder: " + e.getMessage());
            return;
        }
        running = true;
        final MediaCodec current = codec;
        output = new Thread(() -> {
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            while (running) {
                try {
                    int index = current.dequeueOutputBuffer(info, 20000);
                    if (index >= 0) {
                        // Shown at once: a picture that waits only adds to the delay.
                        current.releaseOutputBuffer(index, true);
                        listener.onPicture();
                    }
                } catch (IllegalStateException e) {
                    break;
                }
            }
        }, "tv-video");
        output.start();
    }

    /** One access unit (Annex B). Returns false when the decoder wants a key frame. */
    synchronized boolean feed(byte[] data, int offset, int length, boolean key, long timeUs) {
        if (codec == null) {
            return false;
        }
        if (waitingKey && !key) {
            return true;
        }
        waitingKey = false;
        try {
            int index = codec.dequeueInputBuffer(30000);
            if (index < 0) {
                // The decoder is behind: what comes next depends on this picture.
                waitingKey = true;
                return false;
            }
            ByteBuffer buffer = codec.getInputBuffer(index);
            buffer.clear();
            if (buffer.remaining() < length) {
                codec.queueInputBuffer(index, 0, 0, timeUs, 0);
                waitingKey = true;
                return false;
            }
            buffer.put(data, offset, length);
            codec.queueInputBuffer(index, 0, length, timeUs,
                    key ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);
            return true;
        } catch (IllegalStateException e) {
            listener.onError("video decoder failed");
            waitingKey = true;
            return false;
        }
    }

    int width() {
        return width;
    }

    int height() {
        return height;
    }

    synchronized void stop() {
        running = false;
        if (output != null) {
            try {
                output.join(500);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            output = null;
        }
        if (codec != null) {
            try {
                codec.stop();
            } catch (IllegalStateException e) {
                // Already broken.
            }
            codec.release();
            codec = null;
        }
    }
}
