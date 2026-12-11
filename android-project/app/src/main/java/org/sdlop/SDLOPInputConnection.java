package org.sdlop;

import android.text.Editable;
import android.view.KeyEvent;
import android.view.View;
import android.view.inputmethod.BaseInputConnection;
import android.widget.EditText;

/**
 * InputConnection for the soft keyboard / IME, ported from SDL3's
 * org.libsdl.app.SDLInputConnection (zlib license). It is hosted directly on the
 * SurfaceView (see SDLOPActivity.TouchSurfaceView.onCreateInputConnection) rather
 * than a separate SDLDummyEdit view, so no view-hierarchy restructuring is needed.
 *
 * Like SDL3's current implementation, composing text is committed directly as
 * text input (no separate composition buffer): commitText/setComposingText both
 * diff the editable against the last committed string and forward the change via
 * nativeCommitText (-> SDL_EVENT_TEXT_INPUT) plus simulated scancodes via
 * nativeGenerateScancodeForUnichar so key-listening apps also see the input.
 *
 * Top-level class (not an inner class) so it carries no synthetic outer-instance
 * parameter - keeps the build-tools 30.0.3 d8 MethodParameters workaround intact.
 */
class SDLOPInputConnection extends BaseInputConnection {
    /* The connection the Activity used for SDLOPJNI.registerNatives(), kept so
     * the class's two natives exist from the first commitText onwards: a
     * static native cannot be registered against an instance that has not been
     * created yet, and the first connection is only made when the IME asks
     * for one - which can be before any text arrives, but not before the
     * mechanism that handles it. */
    static SDLOPInputConnection current;

    protected EditText mEditText;
    protected String mCommittedText = "";

    SDLOPInputConnection(View targetView, boolean fullEditor) {
        super(targetView, fullEditor);
        mEditText = new EditText(targetView.getContext());
        current = this;
    }

    @Override
    public Editable getEditable() {
        return mEditText.getEditableText();
    }

    @Override
    public boolean sendKeyEvent(KeyEvent event) {
        // Most soft keyboards do not generate key presses (they use commitText),
        // so this is emptied out to avoid duplicates. Return DOES still generate
        // a key event; use it to optionally hide the keyboard rather than insert.
        if (event.getKeyCode() == KeyEvent.KEYCODE_ENTER) {
            if (SDLOPActivity.onNativeSoftReturnKey()) {
                return true;
            }
        }
        return super.sendKeyEvent(event);
    }

    @Override
    public boolean commitText(CharSequence text, int newCursorPosition) {
        if (!super.commitText(text, newCursorPosition)) {
            return false;
        }
        updateText();
        return true;
    }

    @Override
    public boolean setComposingText(CharSequence text, int newCursorPosition) {
        if (!super.setComposingText(text, newCursorPosition)) {
            return false;
        }
        updateText();
        return true;
    }

    @Override
    public boolean deleteSurroundingText(int beforeLength, int afterLength) {
        // Capture backspace: BaseInputConnection does not generate a key event for
        // it, so synthesize scancodes (SDL3 / libsdl bug 2265 workaround).
        if (beforeLength > 0 && afterLength == 0) {
            while (beforeLength-- > 0) {
                nativeGenerateScancodeForUnichar('\b');
            }
            return true;
        }
        if (!super.deleteSurroundingText(beforeLength, afterLength)) {
            return false;
        }
        updateText();
        return true;
    }

    protected void updateText() {
        final Editable content = getEditable();
        if (content == null) {
            return;
        }

        String text = content.toString();
        int compareLength = Math.min(text.length(), mCommittedText.length());
        int matchLength, offset;

        // Backspace over characters that are no longer in the string.
        for (matchLength = 0; matchLength < compareLength; ) {
            int codePoint = mCommittedText.codePointAt(matchLength);
            if (codePoint != text.codePointAt(matchLength)) {
                break;
            }
            matchLength += Character.charCount(codePoint);
        }
        for (offset = matchLength; offset < mCommittedText.length(); ) {
            int codePoint = mCommittedText.codePointAt(offset);
            nativeGenerateScancodeForUnichar('\b');
            offset += Character.charCount(codePoint);
        }

        if (matchLength < text.length()) {
            String pendingText = text.subSequence(matchLength, text.length()).toString();
            if (!SDLOPActivity.dispatchingKeyEvent()) {
                for (offset = 0; offset < pendingText.length(); ) {
                    int codePoint = pendingText.codePointAt(offset);
                    if (codePoint == '\n') {
                        if (SDLOPActivity.onNativeSoftReturnKey()) {
                            return;
                        }
                    }
                    // Higher code points don't generate simulated scancodes.
                    if (codePoint > 0 && codePoint < 128) {
                        nativeGenerateScancodeForUnichar((char) codePoint);
                    }
                    offset += Character.charCount(codePoint);
                }
            }
            nativeCommitText(pendingText, 0);
        }
        mCommittedText = text;
    }

    public static native void nativeCommitText(String text, int newCursorPosition);

    public static native void nativeGenerateScancodeForUnichar(char c);
}
