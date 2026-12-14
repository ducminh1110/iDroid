// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** One local boot. All timestamps are elapsedRealtime milliseconds. */
final class BootStats {
    final long start;
    long launched = -1, connected = -1, ready = -1, first = -1, last = -1;
    long sampled = -1, fps = -1;
    boolean failed, gpu, serviceGpu;
    Process child;

    // ikernel takes option/value pairs up to the guest executable (kernel/main.cpp).
    static boolean requestsGpu(java.util.List<String> command) {
        for (int i = 1; i + 1 < command.size() && command.get(i).startsWith("-"); i += 2) {
            if ("--gpu".equals(command.get(i)) && !command.get(i + 1).isEmpty()) return true;
        }
        return false;
    }

    synchronized boolean ended() {
        return failed || (child != null && !child.isAlive());
    }
    private long frames, since;

    BootStats(long now, long baseline) {
        start = since = now;
        frames = baseline;
    }

    synchronized void sample(long now, long count) {
        if (now <= since) return;
        if (count > frames) {
            if (first < 0) first = now;
            last = now;
        }
        if (now - since >= 500 && count >= frames) {
            fps = Math.round((count - frames) * 1000.0 / (now - since));
            sampled = now;
        }
        frames = count;
        since = now;
    }

    synchronized void resume(long now, long count) {
        since = now;
        frames = count;
    }

    synchronized void connection(long now) {
        if (connected < 0) connected = now;
    }

    synchronized void home(long now) {
        if (ready < 0) ready = now;
    }
}
