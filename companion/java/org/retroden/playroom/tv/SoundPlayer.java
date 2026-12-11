package org.retroden.playroom.tv;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.os.Build;

import java.util.ArrayDeque;

/**
 * The game's sound as the headset sends it: 20 ms chunks of 16-bit stereo at 24 kHz, played
 * as they come with a short queue. A queue that grows (the Wi-Fi caught up in a burst) is cut
 * back, so the sound never falls further behind the picture than about 150 ms.
 */
final class SoundPlayer {
    static final int RATE = 24000;
    private static final int MOST_QUEUED = 8; // chunks, 160 ms

    private final ArrayDeque<byte[]> queue = new ArrayDeque<>();
    private AudioTrack track;
    private Thread thread;
    private volatile boolean running;
    private volatile boolean muted;

    void setMuted(boolean muted) {
        this.muted = muted;
        if (muted) {
            synchronized (queue) {
                queue.clear();
            }
        }
    }

    boolean isMuted() {
        return muted;
    }

    /** On the socket's thread: a chunk (`length` bytes from `offset`). */
    void feed(byte[] data, int offset, int length) {
        if (muted || length < 4) {
            return;
        }
        byte[] chunk = new byte[length & ~3];
        System.arraycopy(data, offset, chunk, 0, chunk.length);
        synchronized (queue) {
            queue.add(chunk);
            while (queue.size() > MOST_QUEUED) {
                queue.poll();
            }
            queue.notify();
        }
        if (!running) {
            start();
        }
    }

    private synchronized void start() {
        if (running) {
            return;
        }
        int minimum = AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_STEREO,
                AudioFormat.ENCODING_PCM_16BIT);
        try {
            AudioTrack.Builder builder = new AudioTrack.Builder()
                    .setAudioAttributes(new AudioAttributes.Builder()
                            .setUsage(AudioAttributes.USAGE_GAME)
                            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build())
                    .setAudioFormat(new AudioFormat.Builder()
                            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                            .setSampleRate(RATE)
                            .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
                    .setBufferSizeInBytes(Math.max(minimum, RATE * 4 / 10))
                    .setTransferMode(AudioTrack.MODE_STREAM);
            if (Build.VERSION.SDK_INT >= 26) {
                builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
            }
            track = builder.build();
            track.play();
        } catch (RuntimeException e) {
            track = null;
            return;
        }
        running = true;
        final AudioTrack current = track;
        thread = new Thread(() -> {
            while (running) {
                byte[] chunk;
                synchronized (queue) {
                    while (running && queue.isEmpty()) {
                        try {
                            queue.wait(200);
                        } catch (InterruptedException e) {
                            return;
                        }
                    }
                    chunk = queue.poll();
                }
                if (chunk != null) {
                    current.write(chunk, 0, chunk.length);
                }
            }
        }, "tv-sound");
        thread.start();
    }

    synchronized void stop() {
        running = false;
        synchronized (queue) {
            queue.clear();
            queue.notifyAll();
        }
        if (thread != null) {
            try {
                thread.join(500);
            } catch (InterruptedException ignored) {
            }
            thread = null;
        }
        if (track != null) {
            try {
                track.stop();
            } catch (RuntimeException ignored) {
            }
            track.release();
            track = null;
        }
    }
}
