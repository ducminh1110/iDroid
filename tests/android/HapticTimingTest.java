// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.os.SystemClock;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/** Device test for HapticLink's Handler queue. Run with app_process and the panel classes. */
public final class HapticTimingTest implements HapticDetector.Sink {
    private final CountDownLatch ended = new CountDownLatch(1);
    private long start, end;
    private int updates;

    @Override public void tap(float strength, float hz) {
        throw new AssertionError("unexpected tap");
    }

    @Override public void sustain(float strength, float hz) {
        if (updates++ == 0) start = SystemClock.uptimeMillis();
    }

    @Override public void sustainEnd() {
        end = SystemClock.uptimeMillis();
        ended.countDown();
    }

    public static void main(String[] args) throws InterruptedException {
        AtomicInteger delay = new AtomicInteger(150);
        HapticTimingTest recording = new HapticTimingTest();
        try (HapticLink.DelayedSink sink = new HapticLink.DelayedSink(recording, delay::get)) {
            sink.sustain(1f, 150f);
            Thread.sleep(40);
            delay.set(0);
            sink.sustain(0.5f, 150f);
            Thread.sleep(40);
            sink.sustainEnd();
            if (!recording.ended.await(2, TimeUnit.SECONDS)) throw new AssertionError("no end");
            long duration = recording.end - recording.start;
            if (recording.updates != 2 || duration < 50)
                throw new AssertionError(recording.updates + " updates, duration " + duration + " ms");
            System.out.println("HapticTimingTest passed: " + duration + " ms");
        }
    }
}
