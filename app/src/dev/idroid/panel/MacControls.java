// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.text.InputType;
import android.text.TextUtils;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.function.Supplier;

/**
 * Minimal desktop input overlay for macOS (Device.MAC): a floating keyboard toggle that opens
 * Android's soft keyboard (IME) and a compact Mac modifier bar (Esc, Tab, Ctrl, Opt, Cmd,
 * arrows, Spotlight), translating IME text and physical USB/Bluetooth KeyEvents into USB HID
 * keyboard usage page (0x07) packets over PanelLink.
 */
final class MacControls extends FrameLayout {
    // USB HID Keyboard/Keypad usage codes (page 0x07).
    private static final int HID_RETURN = PanelLink.USAGE_RETURN;
    private static final int HID_ESCAPE = 0x29;
    private static final int HID_BACKSPACE = 0x2A;
    private static final int HID_TAB = 0x2B;
    private static final int HID_SPACE = 0x2C;
    private static final int HID_DELETE = 0x4C;
    private static final int HID_RIGHT = 0x4F;
    private static final int HID_LEFT = 0x50;
    private static final int HID_DOWN = 0x51;
    private static final int HID_UP = 0x52;
    private static final int HID_HOME = 0x4A;
    private static final int HID_PGUP = 0x4B;
    private static final int HID_END = 0x4D;
    private static final int HID_PGDN = 0x4E;
    private static final int HID_LCTRL = 0xE0;
    private static final int HID_LSHIFT = 0xE1;
    private static final int HID_LALT = 0xE2;
    private static final int HID_LGUI = MacKeyMap.HID_LGUI;
    private static final int HID_RALT = MacKeyMap.HID_RALT;
    private static final int HID_RGUI = MacKeyMap.HID_RGUI;
    private static final int ALT_GUI_MASK =
            (1 << (HID_LALT - HID_LCTRL)) | (1 << (HID_LGUI - HID_LCTRL))
            | (1 << (HID_RALT - HID_LCTRL)) | (1 << (HID_RGUI - HID_LCTRL));
    static final String PREFS = "mac-controls", PREF_SWAP_ALT_CMD = "swap-alt-cmd";

    private final Supplier<PanelLink> linkSupplier;
    private final InputSink inputSink;
    private final View keyBar;
    private final TextView toggleBtn;
    private final TextView externalBtn;
    private TextView ctrlBtn, altBtn, cmdBtn, swapAltCmdBtn;
    private boolean ctrlLatched, altLatched, cmdLatched, swapAltCmd;
    private boolean keyboardOpen;
    private int pressedModifiers;
    private boolean hideOverlay, hardwareKeyboard;
    private Runnable onExternalToggle;

    MacControls(Context context, Supplier<PanelLink> linkSupplier) {
        super(context);
        this.linkSupplier = linkSupplier;
        this.swapAltCmd = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                .getBoolean(PREF_SWAP_ALT_CMD, false);
        this.hideOverlay = MacDesktop.effectiveHideOverlay(MacDesktopPrefs.load(context));

        inputSink = new InputSink(context);
        addView(inputSink, new LayoutParams(1, 1, Gravity.TOP | Gravity.START));

        // Compact Mac modifier strip shown at top-center only while soft keyboard is open.
        HorizontalScrollView barScroll = new HorizontalScrollView(context);
        barScroll.setHorizontalScrollBarEnabled(false);
        LinearLayout bar = new LinearLayout(context);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(6), dp(4), dp(6), dp(4));
        bar.setBackground(pill(0xCC1C1C1E, dp(16)));

        bar.addView(keyChip("Esc", v -> tapHid(HID_ESCAPE, false)));
        bar.addView(keyChip("Tab", v -> tapHid(HID_TAB, false)));
        ctrlBtn = keyChip("⌃", v -> toggleModifier(HID_LCTRL));
        altBtn = keyChip("⌥", v -> toggleModifier(HID_LALT));
        cmdBtn = keyChip("⌘", v -> toggleModifier(HID_LGUI));
        bar.addView(ctrlBtn);
        bar.addView(altBtn);
        bar.addView(cmdBtn);
        bar.addView(keyChip("←", v -> tapHid(HID_LEFT, false)));
        bar.addView(keyChip("↑", v -> tapHid(HID_UP, false)));
        bar.addView(keyChip("↓", v -> tapHid(HID_DOWN, false)));
        bar.addView(keyChip("→", v -> tapHid(HID_RIGHT, false)));
        bar.addView(keyChip("⌘Space", v -> {
            sendHid(HID_LGUI, true);
            tapHid(HID_SPACE, false);
            sendHid(HID_LGUI, false);
        }));
        swapAltCmdBtn = keyChip("⌥↔⌘", v -> toggleSwapAltCmd());
        styleChip(swapAltCmdBtn, swapAltCmd);
        bar.addView(swapAltCmdBtn);
        bar.addView(keyChip("✕", v -> setKeyboardOpen(false)));
        barScroll.addView(bar);

        LayoutParams barLp = new LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        barLp.topMargin = dp(8);
        keyBar = barScroll;
        keyBar.setVisibility(GONE);
        addView(keyBar, barLp);

        // Unobtrusive floating keyboard button at bottom-right corner.
        toggleBtn = new TextView(context);
        toggleBtn.setText("⌨");
        toggleBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        toggleBtn.setTextColor(0xFFF5F5F7);
        toggleBtn.setGravity(Gravity.CENTER);
        toggleBtn.setBackground(pill(0x991C1C1E, dp(20)));
        toggleBtn.setOnClickListener(v -> setKeyboardOpen(!keyboardOpen));
        LayoutParams btnLp = new LayoutParams(dp(44), dp(40), Gravity.BOTTOM | Gravity.END);
        btnLp.rightMargin = dp(14);
        btnLp.bottomMargin = dp(14);
        addView(toggleBtn, btnLp);

        externalBtn = new TextView(context);
        externalBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        externalBtn.setSingleLine(true);
        externalBtn.setEllipsize(TextUtils.TruncateAt.END);
        externalBtn.setMaxWidth(dp(240));
        externalBtn.setPadding(dp(12), dp(8), dp(12), dp(8));
        externalBtn.setVisibility(GONE);
        externalBtn.setOnClickListener(v -> {
            if (onExternalToggle != null) onExternalToggle.run();
        });
        LayoutParams extLp = new LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.START);
        extLp.leftMargin = dp(14);
        extLp.bottomMargin = dp(14);
        addView(externalBtn, extLp);
    }

    void setOnExternalToggle(Runnable r) {
        onExternalToggle = r;
    }

    void setExternalDisplay(boolean available, boolean active, String label) {
        if (!available) {
            externalBtn.setVisibility(GONE);
            return;
        }
        externalBtn.setVisibility(VISIBLE);
        if (active) {
            externalBtn.setText(label != null && !label.isEmpty() ? label : "External");
            externalBtn.setTextColor(0xFFF5F5F7);
            externalBtn.setBackground(pill(0x991C1C1E, dp(18)));
        } else {
            externalBtn.setText("Use external");
            externalBtn.setTextColor(0xFFAEAEB2);
            externalBtn.setBackground(pill(0x992C2C2E, dp(18)));
        }
    }

    boolean isKeyboardOpen() {
        return keyboardOpen;
    }

    void setKeyboardOpen(boolean open) {
        keyboardOpen = open;
        keyBar.setVisibility(open ? VISIBLE : GONE);
        updateToggleVisibility();
        InputMethodManager imm = getContext().getSystemService(InputMethodManager.class);
        if (open) {
            inputSink.requestFocus();
            if (imm != null) imm.showSoftInput(inputSink, InputMethodManager.SHOW_IMPLICIT);
        } else {
            releaseLatchedModifiers();
            if (imm != null) imm.hideSoftInputFromWindow(inputSink.getWindowToken(), 0);
            inputSink.clearFocus();
        }
    }

    /** Releases all latched and physically held modifier keys (e.g. on focus loss). */
    void releaseAllModifiers() {
        releaseLatchedModifiers();
        int mask = pressedModifiers;
        pressedModifiers = 0;
        for (int i = 0; i < 8; i++) {
            if ((mask & (1 << i)) != 0) sendHid(HID_LCTRL + i, false);
        }
    }

    void reloadPrefs() {
        swapAltCmd = getContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                .getBoolean(PREF_SWAP_ALT_CMD, false);
        hideOverlay = MacDesktop.effectiveHideOverlay(MacDesktopPrefs.load(getContext()));
        styleChip(swapAltCmdBtn, swapAltCmd);
        updateToggleVisibility();
    }

    void updateHardwareKeyboard(Configuration cfg) {
        hardwareKeyboard = cfg != null
                && cfg.keyboard == Configuration.KEYBOARD_QWERTY
                && cfg.hardKeyboardHidden == Configuration.HARDKEYBOARDHIDDEN_NO;
        updateToggleVisibility();
    }

    private void updateToggleVisibility() {
        boolean hide = keyboardOpen || (hideOverlay && hardwareKeyboard);
        toggleBtn.setVisibility(hide ? GONE : VISIBLE);
    }

    /** Handles physical USB/Bluetooth keyboard KeyEvents. Returns true if consumed. */
    boolean handleKeyEvent(KeyEvent e) {
        int code = e.getKeyCode();
        if (code == KeyEvent.KEYCODE_VOLUME_UP || code == KeyEvent.KEYCODE_VOLUME_DOWN
                || code == KeyEvent.KEYCODE_BACK || code == KeyEvent.KEYCODE_HOME) {
            return false;
        }
        int action = e.getAction();
        if (action == KeyEvent.ACTION_MULTIPLE) {
            String chars = e.getCharacters();
            if (chars != null) {
                typeText(chars);
                return true;
            }
            return false;
        }
        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) return false;
        boolean down = action == KeyEvent.ACTION_DOWN;
        int usage = MacKeyMap.androidKeyCodeToHid(code);
        if (usage == 0) usage = MacKeyMap.scanCodeToHid(e.getScanCode());
        if (usage != 0) {
            if (swapAltCmd) usage = MacKeyMap.swapAltCmdUsage(usage);
            boolean mod = MacKeyMap.isModifier(usage);
            if (down && e.getRepeatCount() > 0 && mod) return true;
            if (mod) {
                int bit = 1 << (usage - HID_LCTRL);
                if (down) pressedModifiers |= bit;
                else pressedModifiers &= ~bit;
            }
            sendHid(usage, down);
            if (!down && !mod) releaseLatchedModifiers();
            return true;
        }
        if (down) {
            int ch = e.getUnicodeChar();
            if (ch >= 0x20 && ch <= 0x7E) {
                typeChar((char) ch);
                return true;
            }
        }
        return false;
    }

    private void toggleModifier(int usage) {
        if (usage == HID_LCTRL) {
            ctrlLatched = !ctrlLatched;
            sendHid(HID_LCTRL, ctrlLatched);
            styleChip(ctrlBtn, ctrlLatched);
        } else if (usage == HID_LALT) {
            altLatched = !altLatched;
            sendHid(HID_LALT, altLatched);
            styleChip(altBtn, altLatched);
        } else if (usage == HID_LGUI) {
            cmdLatched = !cmdLatched;
            sendHid(HID_LGUI, cmdLatched);
            styleChip(cmdBtn, cmdLatched);
        }
    }

    private void toggleSwapAltCmd() {
        releaseLatchedModifiers();
        pressedModifiers &= ~ALT_GUI_MASK;
        sendHid(HID_LALT, false);
        sendHid(HID_LGUI, false);
        sendHid(HID_RALT, false);
        sendHid(HID_RGUI, false);
        swapAltCmd = !swapAltCmd;
        getContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                .edit().putBoolean(PREF_SWAP_ALT_CMD, swapAltCmd).apply();
        styleChip(swapAltCmdBtn, swapAltCmd);
    }

    private void releaseLatchedModifiers() {
        if (ctrlLatched) { ctrlLatched = false; sendHid(HID_LCTRL, false); styleChip(ctrlBtn, false); }
        if (altLatched) { altLatched = false; sendHid(HID_LALT, false); styleChip(altBtn, false); }
        if (cmdLatched) { cmdLatched = false; sendHid(HID_LGUI, false); styleChip(cmdBtn, false); }
    }

    private void sendHid(int usage, boolean down) {
        PanelLink link = linkSupplier.get();
        if (link != null && usage != 0) link.hidKey(PanelLink.PAGE_KEYBOARD, usage, down);
    }

    private void tapHid(int usage, boolean shift) {
        if (shift) sendHid(HID_LSHIFT, true);
        sendHid(usage, true);
        sendHid(usage, false);
        if (shift) sendHid(HID_LSHIFT, false);
        if (!MacKeyMap.isModifier(usage)) releaseLatchedModifiers();
    }

    private void typeText(CharSequence text) {
        for (int i = 0; i < text.length(); i++) typeChar(text.charAt(i));
    }

    private void typeChar(char c) {
        if (c == '\n' || c == '\r') { tapHid(HID_RETURN, false); return; }
        if (c == '\t') { tapHid(HID_TAB, false); return; }
        if (c == ' ') { tapHid(HID_SPACE, false); return; }
        if (c >= 'a' && c <= 'z') { tapHid(0x04 + (c - 'a'), false); return; }
        if (c >= 'A' && c <= 'Z') { tapHid(0x04 + (c - 'A'), true); return; }
        if (c >= '1' && c <= '9') { tapHid(0x1E + (c - '1'), false); return; }
        if (c == '0') { tapHid(0x27, false); return; }
        switch (c) {
            case '!': tapHid(0x1E, true); break;
            case '@': tapHid(0x1F, true); break;
            case '#': tapHid(0x20, true); break;
            case '$': tapHid(0x21, true); break;
            case '%': tapHid(0x22, true); break;
            case '^': tapHid(0x23, true); break;
            case '&': tapHid(0x24, true); break;
            case '*': tapHid(0x25, true); break;
            case '(': tapHid(0x26, true); break;
            case ')': tapHid(0x27, true); break;
            case '-': tapHid(0x2D, false); break;
            case '_': tapHid(0x2D, true); break;
            case '=': tapHid(0x2E, false); break;
            case '+': tapHid(0x2E, true); break;
            case '[': tapHid(0x2F, false); break;
            case '{': tapHid(0x2F, true); break;
            case ']': tapHid(0x30, false); break;
            case '}': tapHid(0x30, true); break;
            case '\\': tapHid(0x31, false); break;
            case '|': tapHid(0x31, true); break;
            case ';': tapHid(0x33, false); break;
            case ':': tapHid(0x33, true); break;
            case '\'': tapHid(0x34, false); break;
            case '"': tapHid(0x34, true); break;
            case '`': tapHid(0x35, false); break;
            case '~': tapHid(0x35, true); break;
            case ',': tapHid(0x36, false); break;
            case '<': tapHid(0x36, true); break;
            case '.': tapHid(0x37, false); break;
            case '>': tapHid(0x37, true); break;
            case '/': tapHid(0x38, false); break;
            case '?': tapHid(0x38, true); break;
            default: break;
        }
    }

    private TextView keyChip(String label, OnClickListener click) {
        TextView tv = new TextView(getContext());
        tv.setText(label);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        tv.setGravity(Gravity.CENTER);
        tv.setPadding(dp(10), dp(6), dp(10), dp(6));
        styleChip(tv, false);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.leftMargin = dp(3);
        lp.rightMargin = dp(3);
        tv.setLayoutParams(lp);
        tv.setOnClickListener(click);
        return tv;
    }

    private void styleChip(TextView tv, boolean active) {
        tv.setTextColor(active ? Color.BLACK : 0xFFF5F5F7);
        tv.setBackground(pill(active ? 0xFF3DDC84 : 0xFF2C2C2E, dp(10)));
    }

    private GradientDrawable pill(int color, int radius) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(color);
        d.setCornerRadius(radius);
        return d;
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v,
                getResources().getDisplayMetrics()));
    }

    /** Hidden focusable view receiving Android IME text commits and forwarding them to macOS. */
    private final class InputSink extends View {
        InputSink(Context context) {
            super(context);
            setFocusable(true);
            setFocusableInTouchMode(true);
        }

        @Override
        public boolean onCheckIsTextEditor() {
            return true;
        }

        @Override
        public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
            outAttrs.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
                    | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
            outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN | EditorInfo.IME_FLAG_NO_EXTRACT_UI
                    | EditorInfo.IME_ACTION_NONE;
            return new BaseInputConnection(this, false) {
                @Override
                public boolean commitText(CharSequence text, int newCursorPosition) {
                    if (text != null && text.length() > 0) typeText(text);
                    return true;
                }

                @Override
                public boolean deleteSurroundingText(int beforeLength, int afterLength) {
                    for (int i = 0; i < beforeLength; i++) tapHid(HID_BACKSPACE, false);
                    for (int i = 0; i < afterLength; i++) tapHid(HID_DELETE, false);
                    return true;
                }

                @Override
                public boolean sendKeyEvent(KeyEvent event) {
                    return handleKeyEvent(event) || super.sendKeyEvent(event);
                }
            };
        }
    }
}
