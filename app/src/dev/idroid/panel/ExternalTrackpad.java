// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Normalizes touch trackpad coordinates on the phone view when an external macOS display
 * is active, so equal finger distances in X and Y move the macOS cursor by equal pixel
 * distances without portrait-to-landscape aspect distortion.
 */
final class ExternalTrackpad {
    private ExternalTrackpad() {}

    static float verticalScale(int viewW, int viewH, float panelAspect) {
        if (viewW <= 0 || viewH <= 0 || Float.isNaN(panelAspect) || Float.isInfinite(panelAspect)
                || panelAspect <= 0f) {
            return 0f;
        }
        return Math.min(panelAspect / viewW, 1f / viewH);
    }

    static float normalizeX(float px, int viewW, int viewH, float panelAspect) {
        float k = verticalScale(viewW, viewH, panelAspect);
        if (k <= 0f) return viewW > 0 ? clamp01(px / viewW) : 0.5f;
        return clamp01(0.5f + (px - viewW * 0.5f) * (k / panelAspect));
    }

    static float normalizeY(float py, int viewW, int viewH, float panelAspect) {
        float k = verticalScale(viewW, viewH, panelAspect);
        if (k <= 0f) return viewH > 0 ? clamp01(py / viewH) : 0.5f;
        return clamp01(0.5f + (py - viewH * 0.5f) * k);
    }

    private static float clamp01(float v) {
        return v < 0f ? 0f : (v > 1f ? 1f : v);
    }
}
