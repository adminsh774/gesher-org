/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher;

import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.media.Image;
import android.media.ImageReader;
import android.view.Surface;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

/**
 * ImageReader's BufferQueue contract with a Canvas producer (docs/media.md,
 * "Video"): maxImages bounds the acquired images (IllegalStateException past it,
 * as acquireNextImage/acquireLatestImage document), a closed image returns its
 * slot, a producer on another thread never shows a consumer a torn frame (each
 * frame is one solid colour naming its sequence number), frames arrive in
 * order, and closing the reader under a running producer ends it with
 * Android's exception rather than a crash or a hang.
 */
public final class ImageReaderSlotsTest {
    private static int checks;

    static void check(boolean value, String label) {
        checks++;
        if (!value) throw new AssertionError(label);
    }

    // Frame n's colour: red and green carry n, blue marks a producer frame.
    static int colour(int n) {
        return Color.argb(255, n & 0xff, (n >> 8) & 0xff, 0x5a);
    }

    static void post(Surface surface, int n) {
        Canvas canvas = surface.lockCanvas(null);
        canvas.drawColor(colour(n));
        surface.unlockCanvasAndPost(canvas);
    }

    /** The frame number an image holds, or -1 when its pixels are not one solid producer colour. */
    static int frameOf(Image image) {
        Image.Plane plane = image.getPlanes()[0];
        ByteBuffer pixels = plane.getBuffer();
        int rowStride = plane.getRowStride();
        int r = pixels.get(0) & 0xff, g = pixels.get(1) & 0xff, b = pixels.get(2) & 0xff;
        int a = pixels.get(3) & 0xff;
        if (b != 0x5a || a != 255) return -1;
        for (int y = 0; y < image.getHeight(); y++) {
            for (int x = 0; x < image.getWidth(); x++) {
                int at = y * rowStride + x * 4;
                if ((pixels.get(at) & 0xff) != r || (pixels.get(at + 1) & 0xff) != g
                        || (pixels.get(at + 2) & 0xff) != b || (pixels.get(at + 3) & 0xff) != a) {
                    return -1;
                }
            }
        }
        return r | (g << 8);
    }

    static void maxImages() {
        try (ImageReader reader = ImageReader.newInstance(8, 6, PixelFormat.RGBA_8888, 2)) {
            Surface surface = reader.getSurface();
            post(surface, 1);
            Image first = reader.acquireNextImage();
            check(first != null && frameOf(first) == 1, "first frame acquired");
            post(surface, 2);
            Image second = reader.acquireNextImage();
            check(second != null && frameOf(second) == 2, "second frame acquired");
            post(surface, 3);
            boolean refused = false;
            try {
                Image extra = reader.acquireNextImage();
                if (extra != null) extra.close();
            } catch (IllegalStateException expected) {
                refused = true;
            }
            check(refused, "acquireNextImage past maxImages throws IllegalStateException");
            refused = false;
            try {
                Image extra = reader.acquireLatestImage();
                if (extra != null) extra.close();
            } catch (IllegalStateException expected) {
                refused = true;
            }
            check(refused, "acquireLatestImage past maxImages throws IllegalStateException");
            check(frameOf(first) == 1 && frameOf(second) == 2,
                    "acquired images keep their frames while the producer posts");
            first.close();
            Image third = reader.acquireNextImage();
            check(third != null && frameOf(third) == 3, "a closed image returns its slot to the queue");
            third.close();
            second.close();
            check(reader.acquireNextImage() == null, "nothing is pending once every frame was taken");
            // Released slots are reused: many more frames than maxImages pass through.
            for (int n = 4; n < 40; n++) {
                post(surface, n);
                try (Image image = reader.acquireLatestImage()) {
                    check(image != null && frameOf(image) == n, "each later frame is delivered whole");
                }
            }
        }
    }

    static void concurrentChurn() throws Exception {
        final int frames = 240;
        try (ImageReader reader = ImageReader.newInstance(32, 24, PixelFormat.RGBA_8888, 3)) {
            Surface surface = reader.getSurface();
            AtomicReference<Throwable> producerFailure = new AtomicReference<>();
            Thread producer = new Thread(() -> {
                try {
                    for (int n = 1; n <= frames; n++) post(surface, n);
                } catch (Throwable t) {
                    producerFailure.set(t);
                }
            }, "slots-producer");
            producer.start();
            int last = 0, received = 0, torn = 0, reordered = 0, overLimit = 0;
            long lastTimestamp = Long.MIN_VALUE;
            List<Image> held = new ArrayList<>();
            long deadline = System.nanoTime() + 60_000_000_000L;
            boolean finalLook = false;
            while (last < frames && System.nanoTime() < deadline) {
                Image image;
                try {
                    image = (received % 7 == 3) ? reader.acquireNextImage() : reader.acquireLatestImage();
                } catch (IllegalStateException atLimit) {
                    overLimit++;
                    for (Image h : held) h.close();
                    held.clear();
                    continue;
                }
                if (image == null) {
                    // The producer may have queued its last frame after this
                    // acquire looked: once it has ended, look once more, then stop.
                    if (!producer.isAlive()) {
                        if (finalLook) break;
                        finalLook = true;
                    }
                    Thread.yield();
                    continue;
                }
                int n = frameOf(image);
                if (n < 0) torn++;
                else if (n <= last) reordered++;
                else last = n;
                if (image.getTimestamp() < lastTimestamp) reordered++;
                lastTimestamp = image.getTimestamp();
                received++;
                // Keep some images to run the queue at its maxImages limit.
                if (received % 5 == 0) held.add(image); else image.close();
            }
            for (Image h : held) h.close();
            producer.join(30_000);
            check(!producer.isAlive(), "producer finished");
            check(producerFailure.get() == null, "producer never failed: " + producerFailure.get());
            check(torn == 0, "no acquired frame mixes two frames (no tearing)");
            check(reordered == 0, "frames and timestamps arrive in order");
            check(received > 0 && last == frames, "the last frame reaches the consumer");
            System.out.println("INFO churn: received " + received + " of " + frames
                    + " frames, " + overLimit + " acquires at maxImages");
        }
    }

    static void closeUnderProducer() throws Exception {
        ImageReader reader = ImageReader.newInstance(16, 16, PixelFormat.RGBA_8888, 2);
        Surface surface = reader.getSurface();
        AtomicInteger posted = new AtomicInteger();
        AtomicReference<Throwable> ended = new AtomicReference<>();
        Thread producer = new Thread(() -> {
            try {
                for (int n = 1; n < 1_000_000; n++) {
                    post(surface, n & 0xffff);
                    posted.incrementAndGet();
                }
            } catch (Throwable t) {
                ended.set(t);
            }
        }, "slots-abandoned-producer");
        producer.start();
        while (posted.get() < 20 && producer.isAlive()) Thread.yield();
        Image kept = reader.acquireLatestImage();
        reader.close();
        producer.join(30_000);
        check(!producer.isAlive(), "a producer of a closed reader stops instead of hanging");
        Throwable t = ended.get();
        check(t instanceof IllegalStateException || t instanceof IllegalArgumentException,
                "the producer of a closed reader gets Android's exception: " + t);
        if (kept != null) kept.close();
    }

    public static void main(String[] args) throws Exception {
        // ImageReader's and Surface's natives (an app process has them registered at start).
        System.loadLibrary("android_runtime");
        maxImages();
        concurrentChurn();
        closeUnderProducer();
        System.out.println("ImageReaderSlotsTest all passed: " + checks + " checks");
    }
}
