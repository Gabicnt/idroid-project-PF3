// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Host test for PanelView's retry button (no Android, no device): where the button
 * is drawn under the failure's detail line, and which taps land on it. The drawing
 * itself (Canvas, Paint) is Android's and is not tested here, only the bounds the
 * drawing and the touch both use.
 */
public final class PanelViewTest {
    public static void main(String[] args) {
        int failures = 0;
        // A 1080-wide panel, the detail line at y 1500, a 200-wide "Try again".
        float[] b = PanelView.retryBounds(1080, 540, 1500, 200);
        failures += check("centered", b[0] + b[2], 1080);
        failures += check("below the detail", b[1] > 1500, true);
        failures += check("wider than the label", b[2] - b[0] > 200, true);
        failures += check("tall enough to tap", b[3] - b[1] >= 48, true);
        failures += check("center is on it", PanelView.insideBounds(540, (b[1] + b[3]) / 2, b), true);
        failures += check("edge is on it", PanelView.insideBounds(b[0], b[1], b), true);
        failures += check("left of it is not", PanelView.insideBounds(b[0] - 1, (b[1] + b[3]) / 2, b), false);
        failures += check("right of it is not", PanelView.insideBounds(b[2] + 1, (b[1] + b[3]) / 2, b), false);
        failures += check("above it is not", PanelView.insideBounds(540, b[1] - 1, b), false);
        failures += check("below it is not", PanelView.insideBounds(540, b[3] + 1, b), false);
        failures += check("no button is not", PanelView.insideBounds(540, 1500, null), false);
        if (failures > 0) {
            System.out.println("PanelViewTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("PanelViewTest: ok");
    }

    private static int check(String name, float got, float want) {
        if (Math.abs(got - want) > 0.01f) {
            System.out.println("FAIL " + name + ": got " + got + ", want " + want);
            return 1;
        }
        return 0;
    }

    private static int check(String name, boolean got, boolean want) {
        if (got != want) {
            System.out.println("FAIL " + name + ": got " + got + ", want " + want);
            return 1;
        }
        return 0;
    }
}
