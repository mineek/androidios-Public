package com.android.webview.chromium;

import android.os.SystemClock;
import android.text.Editable;
import android.text.InputType;
import android.text.Selection;
import android.view.KeyEvent;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;

/** Between Android's keyboard and a field of a page. Knows the field's text, and tells the page what changes. */
final class Typing extends BaseInputConnection {
    private final Page page;
    private final Editable text;
    static long last;                      // when something was typed

    Typing(Page page, String text, int start, int end) {
        super(page.view, true);
        this.page = page;
        this.text = Editable.Factory.getInstance().newEditable(text);
        Selection.setSelection(this.text, Math.min(start, text.length()), Math.min(end, text.length()));
    }
    @Override public Editable getEditable() { return text; }

    private void replace(CharSequence with) {
        int a = getComposingSpanStart(text), b = getComposingSpanEnd(text);
        String old = a >= 0 && b >= 0 ? text.subSequence(Math.min(a, b), Math.max(a, b)).toString() : "", now = with.toString();
        int same = 0;
        while (same < old.length() && same < now.length() && old.charAt(same) == now.charAt(same)) same++;
        if (same > 0 && Character.isHighSurrogate(old.charAt(same - 1))) same--;
        send(old.codePointCount(same, old.length()), now.substring(same));
    }
    private void send(int delete, String insert) {
        if (delete == 0 && insert.isEmpty()) return;
        last = SystemClock.uptimeMillis();
        page.send("type", "delete", delete, "text", insert);
    }
    @Override public boolean commitText(CharSequence with, int cursor) {
        if (with.toString().equals("\n")) { finishComposingText(); enter(); return true; }
        replace(with);
        return super.commitText(with, cursor);
    }
    @Override public boolean setComposingText(CharSequence with, int cursor) { replace(with); return super.setComposingText(with, cursor); }
    @Override public boolean deleteSurroundingText(int before, int after) {
        int at = Math.min(Selection.getSelectionStart(text), Selection.getSelectionEnd(text)), from = Math.max(0, at - before);
        if (before > 0) send(at > from ? Character.codePointCount(text, from, at) : 1, "");      // the page may have more than we know
        return super.deleteSurroundingText(before, 0);
    }
    @Override public boolean deleteSurroundingTextInCodePoints(int before, int after) {
        if (before > 0) send(before, "");
        return super.deleteSurroundingTextInCodePoints(before, 0);
    }
    void enter() { last = SystemClock.uptimeMillis(); page.send("enter"); }
    @Override public boolean performEditorAction(int action) { enter(); return true; }
    @Override public boolean sendKeyEvent(KeyEvent event) { return key(event); }

    boolean key(KeyEvent event) {
        int code = event.getKeyCode(), c = event.getUnicodeChar();
        boolean ours = code == KeyEvent.KEYCODE_DEL || code == KeyEvent.KEYCODE_ENTER || code == KeyEvent.KEYCODE_NUMPAD_ENTER || (c != 0 && !event.isCtrlPressed() && (c & 0x80000000) == 0);
        if (!ours) return false;
        if (event.getAction() != KeyEvent.ACTION_DOWN) return true;
        if (code == KeyEvent.KEYCODE_ENTER || code == KeyEvent.KEYCODE_NUMPAD_ENTER) { finishComposingText(); enter(); }
        else if (code == KeyEvent.KEYCODE_DEL) {
            int a = Selection.getSelectionStart(text), b = Selection.getSelectionEnd(text);
            finishComposingText();
            if (a != b) { send(1, ""); text.delete(Math.min(a, b), Math.max(a, b)); } else deleteSurroundingText(1, 0);
        } else { finishComposingText(); commitText(new String(Character.toChars(c)), 1); }
        return true;
    }

    static void describe(EditorInfo info, String type, String mode, String hint, boolean form) {
        int t = InputType.TYPE_CLASS_TEXT;
        switch (type) {
            case "email": t |= InputType.TYPE_TEXT_VARIATION_WEB_EMAIL_ADDRESS; break;
            case "password": t |= InputType.TYPE_TEXT_VARIATION_WEB_PASSWORD; break;
            case "url": t |= InputType.TYPE_TEXT_VARIATION_URI; break;
            case "tel": t = InputType.TYPE_CLASS_PHONE; break;
            case "number": t = InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL | InputType.TYPE_NUMBER_FLAG_SIGNED; break;
            case "textarea": t |= InputType.TYPE_TEXT_VARIATION_WEB_EDIT_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_CAP_SENTENCES | InputType.TYPE_TEXT_FLAG_AUTO_CORRECT; break;
            default: t |= InputType.TYPE_TEXT_VARIATION_WEB_EDIT_TEXT;
        }
        switch (mode) {
            case "numeric": t = InputType.TYPE_CLASS_NUMBER | (type.equals("password") ? InputType.TYPE_NUMBER_VARIATION_PASSWORD : 0); break;
            case "decimal": t = InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL; break;
            case "tel": t = InputType.TYPE_CLASS_PHONE; break;
            case "email": t = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_WEB_EMAIL_ADDRESS; break;
            case "url": t = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI; break;
        }
        info.inputType = t;
        int action = hint.equals("next") ? EditorInfo.IME_ACTION_NEXT : hint.equals("done") ? EditorInfo.IME_ACTION_DONE : hint.equals("send") ? EditorInfo.IME_ACTION_SEND
                : hint.equals("search") || type.equals("search") ? EditorInfo.IME_ACTION_SEARCH : type.equals("textarea") ? EditorInfo.IME_ACTION_NONE : form ? EditorInfo.IME_ACTION_GO : EditorInfo.IME_ACTION_DONE;
        info.imeOptions = action | EditorInfo.IME_FLAG_NO_FULLSCREEN | EditorInfo.IME_FLAG_NO_EXTRACT_UI;
    }
}
