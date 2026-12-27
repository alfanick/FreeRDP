// SPDX-License-Identifier: Apache-2.0
import { createKeys } from './keys.js';

// KeyboardEvent.code maps physical keys onto RDP set-1 scan codes. Bit 8
// represents the E0 prefix. Text from IMEs and soft keyboards uses Unicode.
const keys = new Map();
function row(first, codes) {
  codes.split(' ').forEach((key, i) => keys.set(key, first + i));
}
row(1, 'Escape Digit1 Digit2 Digit3 Digit4 Digit5 Digit6 Digit7 Digit8 Digit9 Digit0 Minus Equal Backspace Tab');
row(0x10, 'KeyQ KeyW KeyE KeyR KeyT KeyY KeyU KeyI KeyO KeyP BracketLeft BracketRight Enter ControlLeft');
row(0x1e, 'KeyA KeyS KeyD KeyF KeyG KeyH KeyJ KeyK KeyL Semicolon Quote Backquote ShiftLeft Backslash');
row(0x2c, 'KeyZ KeyX KeyC KeyV KeyB KeyN KeyM Comma Period Slash ShiftRight NumpadMultiply AltLeft Space CapsLock');
row(0x3b, 'F1 F2 F3 F4 F5 F6 F7 F8 F9 F10 NumLock ScrollLock');
row(0x47, 'Numpad7 Numpad8 Numpad9 NumpadSubtract Numpad4 Numpad5 Numpad6 NumpadAdd Numpad1 Numpad2 Numpad3 Numpad0 NumpadDecimal');
row(0x56, 'IntlBackslash F11 F12');
row(0x11c, 'NumpadEnter ControlRight');
row(0x135, 'NumpadDivide');
row(0x138, 'AltRight');
row(0x147, 'Home ArrowUp PageUp');
row(0x14b, 'ArrowLeft');
row(0x14d, 'ArrowRight');
row(0x14f, 'End ArrowDown PageDown Insert Delete');
row(0x15b, 'MetaLeft MetaRight ContextMenu');

// Some iPad keyboards omit code, particularly for non-printing keys.
// Prefer the physical key when known so remote layouts and shortcuts work.
const legacy = new Map([
  [8, 'Backspace'], [9, 'Tab'], [13, 'Enter'], [16, 'Shift'], [17, 'Control'],
  [18, 'Alt'], [27, 'Escape'], [32, 'Space'], [33, 'PageUp'], [34, 'PageDown'],
  [35, 'End'], [36, 'Home'], [37, 'ArrowLeft'], [38, 'ArrowUp'], [39, 'ArrowRight'],
  [40, 'ArrowDown'], [45, 'Insert'], [46, 'Delete'], [91, 'MetaLeft'], [93, 'MetaRight']
]);
function physicalKey(event) {
  if (keys.has(event.code)) return keys.get(event.code);
  const key = event.key && event.key !== 'Unidentified' ? event.key : legacy.get(event.keyCode);
  if (['Control', 'Alt', 'Shift', 'Meta'].includes(key))
    return keys.get(key + (event.location === 2 ? 'Right' : 'Left'));
  if (keys.has(key)) return keys.get(key);
  if (key === 'Return') return keys.get('Enter');
  if (key === 'Esc') return keys.get('Escape');
  if (key === ' ') return keys.get('Space');
  const ascii = key || String.fromCharCode(event.keyCode);
  if (/^[a-zA-Z]$/.test(ascii)) return keys.get('Key' + ascii.toUpperCase());
  if (/^[0-9]$/.test(ascii)) return keys.get('Digit' + ascii);
}

const buttons = [0x1000, 0x2000, 0x4000];
const DOWN = 0x8000, MOVE = 0x0800, HWHEEL = 0x0400, WHEEL = 0x0200;

export function enableInput(client, canvas, keyboard, button, closeTools = () => {},
                            counts = { events: 0, sent: 0 }) {
  const surface = canvas.parentElement;
  const panel = document.getElementById('key-panel');
  const held = new Set();
  let pressed = 0, x = 0, y = 0;
  let composing = false, sent = null, resetSent;
  let resetKeys;
  const connected = () => !document.hidden && document.body.dataset.state === 'connected';
  function key(scan, down) {
    client._web_key(scan & 255, Number(down), scan >> 8);
    if (down) counts.sent++;
  }
  const pointer = flags => client._web_pointer(x, y, flags);

  function release() {
    for (const scan of held) key(scan, false);
    held.clear();
    setButtons(0);
    composing = false;
    sent = null;
    resetKeys?.();
  }

  function type(text) {
    for (let i = 0; i < text.length; i++) {
      const unit = text.charCodeAt(i);
      client._web_unicode(unit, 1);
      client._web_unicode(unit, 0);
      counts.sent++;
    }
  }

  // WebKit can report one edit through keydown, beforeinput and input, or
  // commit the same IME text again just after compositionend.
  function remember(edit, before = false, scan = 0) {
    sent = { edit, before, scan };
    clearTimeout(resetSent);
    resetSent = setTimeout(() => { sent = null; }, 0);
  }

  function onKey(event) {
    if (!connected()) return;
    const scan = physicalKey(event);
    if (event.type === 'keyup') {
      // Focus may have moved to a local control between down and up.
      if (scan && held.delete(scan)) {
        event.preventDefault();
        key(scan, false);
      }
      // A real edit focus gets the first hardware event through on iPad.
      // End it once the whole chord is up so the browser can dismiss its
      // accessory bar. Never close the user's explicit keyboard panel.
      if (event.isTrusted && counts.sent && !held.size && !pressed && !composing &&
          !event.isComposing && keyboard.parentElement === surface && document.activeElement === keyboard)
        canvas.focus({ preventScroll: true });
      return;
    }
    const target = event.target;
    if (target !== canvas && target !== keyboard) {
      // WebKit can dispatch hardware keys at the document after a tap.
      // Never intercept another field, a toolbar action or a local dialog.
      if (![document, window, document.body, document.documentElement, surface, surface.parentElement].includes(target) ||
          ![canvas, keyboard, document.body].includes(document.activeElement)) return;
    }
    // A working hardware keyboard can send its first key between hover
    // and click. Leave the canvas in charge in that case.
    if (!pressed && keyboard.parentElement === surface && document.activeElement !== keyboard)
      restoreEditor();
    // A legacy keypress can be the only printable event from a web view.
    // A handled keydown has already emitted its scan code or Unicode edit.
    if (event.type === 'keypress') {
      if (composing || event.isComposing || event.key === 'Dead') return;
      if (sent || (scan && held.has(scan))) {
        event.preventDefault();
        return;
      }
      const char = event.key && [...event.key].length === 1 ? event.key :
        event.charCode >= 32 && event.charCode <= 0x10ffff ? String.fromCodePoint(event.charCode) : '';
      const code = event.charCode === 13 ? 0x1c : physicalKey({ code: event.code, key: char });
      if (!code && !char) return;
      event.preventDefault();
      counts.events++;
      if (code) {
        key(code, true);
        key(code, false);
      } else type(char);
      remember(code === 0x1c ? code : char);
      return;
    }
    counts.events++;
    // A WebKit input method can mark a hardware event as processed even
    // when it gives us a real physical code and never commits an edit.
    if (composing || event.isComposing || event.key === 'Dead') return;
    const processed = event.key === 'Process' || event.keyCode === 229;
    if (processed && !scan && (!event.key || [...event.key].length !== 1)) return;
    sent = null;
    if (scan) {
      event.preventDefault();
      held.add(scan);
      key(scan, true);
      remember([0x0e, 0x153, 0x1c].includes(scan) ? scan : event.key, false, processed ? scan : 0);
    } else if (event.key && [...event.key].length === 1) {
      event.preventDefault();
      type(event.key);
      remember(event.key);
    }
  }

  window.addEventListener('keydown', onKey, true);
  window.addEventListener('keypress', onKey, true);
  window.addEventListener('keyup', onKey, true);
  canvas.addEventListener('blur', event => {
    // WebKit can omit the destination of the native focus change. Let
    // pointerup/cancel release the remote button during the first drag.
    if (keyboard.parentElement === surface &&
        (event.relatedTarget === keyboard || (!event.relatedTarget && pressed))) return;
    release();
  });
  keyboard.addEventListener('blur', release);
  window.addEventListener('blur', release);
  document.addEventListener('visibilitychange', () => { if (document.hidden) release(); });

  const guard = '\u200b';
  function clear() {
    // Keep one character behind the caret so iOS emits deleteContentBackward.
    keyboard.value = guard;
    keyboard.setSelectionRange(1, 1);
  }

  function focusDesktop() {
    const target = panel.classList.contains('open') ? keyboard : canvas;
    target.focus({ preventScroll: true });
  }

  // Firefox on iPad can ignore hardware keys until a *native click*
  // reaches an editor. On mouse hover make the existing typing field the
  // desktop surface until the first complete keystroke. Touch alone never arms it.
  function restoreEditor() {
    if (keyboard.parentElement === surface)
      panel.insertBefore(keyboard, document.getElementById('hide-keys'));
  }
  const ipad = /iPad/.test(navigator.userAgent) ||
    (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1);
  if (ipad) {
    function armEditor(event) {
      if (counts.sent || keyboard.parentElement === surface ||
          !event.isTrusted || event.pointerType !== 'mouse' || event.buttons ||
          ![canvas, document.body].includes(document.activeElement) ||
          !connected() || held.size || pressed || composing || panel.classList.contains('open')) return;
      surface.append(keyboard);
      clear();
    }
    // If the cursor was inside the canvas when input became available
    // there may be no pointerover. Stop arming after the first real focus.
    surface.addEventListener('pointerover', armEditor);
    surface.addEventListener('pointermove', armEditor);
    keyboard.addEventListener('focus', () => {
      surface.removeEventListener('pointerover', armEditor);
      surface.removeEventListener('pointermove', armEditor);
    }, { once: true });
    keyboard.addEventListener('blur', restoreEditor);
    surface.addEventListener('pointerleave', () => {
      if (!pressed && document.activeElement !== keyboard) restoreEditor();
    });
  }

  function tapKey(code, modifiers) {
    if (!connected() || !panel.classList.contains('open')) return;
    const scan = keys.get(code);
    if (!scan || held.has(scan)) return;
    counts.events++;
    const extra = modifiers.map(code => keys.get(code)).filter(scan => !held.has(scan));
    for (const mod of extra) key(mod, true);
    key(scan, true);
    key(scan, false);
    for (const mod of extra.reverse()) key(mod, false);
  }

  function showKeyboard(open) {
    closeTools();
    keyboard.blur();
    restoreEditor();
    if (open && !resetKeys)
      resetKeys = createKeys(document.getElementById('keys'), tapKey, () => showKeyboard(false));
    // Keep focus synchronous with the tap so WebKit can start text input.
    panel.classList.toggle('open', open);
    button.setAttribute('aria-expanded', String(open));
    if (!open) resetKeys?.();
    focusDesktop();
    clear();
  }
  button.addEventListener('click', () => showKeyboard(!panel.classList.contains('open')));
  document.getElementById('hide-keys').addEventListener('click', () => showKeyboard(false));
  keyboard.addEventListener('click', () => {
    if (!composing) clear();
  });
  keyboard.addEventListener('compositionstart', () => { composing = true; sent = null; });
  keyboard.addEventListener('compositionend', event => {
    composing = false;
    if (event.data && document.activeElement === keyboard && document.body.dataset.state === 'connected') {
      counts.events++;
      type(event.data);
      remember(event.data);
    }
    clear();
  });

  function edit(event) {
    if (composing || event.isComposing || document.activeElement !== keyboard ||
        document.body.dataset.state !== 'connected') return;
    const before = event.type !== 'input';
    if (before && !event.cancelable) return;
    const scan = {
      deleteContentBackward: 0x0e, deleteContentForward: 0x153,
      insertLineBreak: 0x1c, insertParagraph: 0x1c
    }[event.inputType];
    const textual = !event.inputType || ['insertText', 'insertFromComposition',
      'insertCompositionText', 'insertReplacementText'].includes(event.inputType);
    if (before && textual && !event.data) return; // Read the resulting value on input.
    if (before) event.preventDefault();
    const value = keyboard.value;
    const text = textual && (event.data || (value.startsWith(guard) ? value.slice(1) : value));
    const change = scan || text;
    const duplicate = change === sent?.edit ||
      (sent?.scan && text && physicalKey({ key: text }) === sent.scan);
    if (change && (!duplicate || (before && sent.before === event.type))) {
      counts.events++;
      if (scan) {
        key(scan, true);
        key(scan, false);
      } else type(text);
    }
    if (before) remember(change, event.type);
    else {
      sent = null;
      clear();
    }
  }
  keyboard.addEventListener('beforeinput', edit);
  keyboard.addEventListener('textInput', edit);
  keyboard.addEventListener('input', edit);

  function setButtons(next) {
    buttons.forEach((flag, index) => {
      const bit = 1 << index;
      if ((pressed ^ next) & bit) pointer(flag | (next & bit ? DOWN : 0));
    });
    pressed = next;
  }

  function position(event) {
    const r = canvas.getBoundingClientRect();
    if (!r.width || !r.height) return;
    x = Math.max(0, Math.min(canvas.width - 1, Math.floor((event.clientX - r.left) * canvas.width / r.width)));
    y = Math.max(0, Math.min(canvas.height - 1, Math.floor((event.clientY - r.top) * canvas.height / r.height)));
    pointer(MOVE);
  }

  function onPointer(event) {
    if (!event.isPrimary) return;
    if (event.type === 'pointerdown') {
      // Let the browser focus the field directly. A subsequent click on
      // the canvas must not end the editing session or steal its focus.
      if (event.pointerType !== 'mouse' && keyboard.parentElement === surface) {
        event.preventDefault();
        keyboard.blur();
        restoreEditor();
      }
      if (keyboard.parentElement !== surface) focusDesktop();
      const target = event.target === keyboard && keyboard.parentElement === surface ? keyboard : canvas;
      target.setPointerCapture(event.pointerId);
    }
    position(event);
    setButtons(event.buttons & 7);
  }

  for (const name of ['pointerdown', 'pointerup', 'pointermove']) surface.addEventListener(name, onPointer);
  // Preserve WebKit's native touch activation. Cancelling pointerdown can
  // prevent a web view from becoming the keyboard's first responder.
  surface.addEventListener('mousedown', event => {
    if (panel.classList.contains('open') || document.activeElement === keyboard) event.preventDefault();
  });
  for (const name of ['pointercancel', 'lostpointercapture']) {
    surface.addEventListener(name, event => { if (event.isPrimary) setButtons(0); });
  }
  surface.addEventListener('contextmenu', event => event.preventDefault());
  surface.addEventListener('wheel', event => {
    event.preventDefault();
    position(event);
    const factor = event.deltaMode === 0 ? 1.2 : event.deltaMode === 1 ? 40 : 120;
    for (const [flags, delta] of [[WHEEL, -event.deltaY], [HWHEEL, event.deltaX]]) {
      if (delta) {
        const amount = Math.max(1, Math.min(255, Math.round(Math.abs(delta) * factor)));
        pointer(flags | ((Math.sign(delta) * amount) & 0x1ff));
      }
    }
  }, { passive: false });

  focusDesktop();
  return release;
}
