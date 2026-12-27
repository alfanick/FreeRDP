// SPDX-License-Identifier: Apache-2.0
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

const buttons = [0x1000, 0x2000, 0x4000];
const DOWN = 0x8000, MOVE = 0x0800, HWHEEL = 0x0400, WHEEL = 0x0200;

export function enableInput(client, canvas, keyboard, button) {
  const held = new Set();
  let pressed = 0, x = 0, y = 0;
  const key = (scan, down) => client._web_key(scan & 255, Number(down), scan >> 8);
  const pointer = flags => client._web_pointer(x, y, flags);

  function release() {
    for (const scan of held) key(scan, false);
    held.clear();
    setButtons(0);
  }

  function type(text) {
    for (let i = 0; i < text.length; i++) {
      const unit = text.charCodeAt(i);
      client._web_unicode(unit, 1);
      client._web_unicode(unit, 0);
    }
  }

  function onKey(event) {
    if (event.isComposing || event.key === 'Process') return;
    const scan = keys.get(event.code);
    const down = event.type === 'keydown';
    if (scan) {
      event.preventDefault();
      if (down) held.add(scan);
      else if (!held.delete(scan)) return;
      key(scan, down);
    } else if (down && event.target === canvas && event.key && [...event.key].length === 1) {
      event.preventDefault();
      type(event.key);
    }
  }

  for (const elem of [keyboard, canvas]) {
    elem.addEventListener('keydown', onKey);
    elem.addEventListener('keyup', onKey);
    elem.addEventListener('blur', release);
  }
  window.addEventListener('blur', release);
  document.addEventListener('visibilitychange', () => { if (document.hidden) release(); });

  function clear() {
    // Keep one character behind the caret so iOS emits deleteContentBackward.
    keyboard.value = ' ';
    keyboard.setSelectionRange(1, 1);
  }

  button.addEventListener('click', () => {
    clear();
    keyboard.focus({ preventScroll: true });
  });
  keyboard.addEventListener('beforeinput', event => {
    if (event.isComposing || event.inputType === 'insertCompositionText') return;
    const scan = {
      deleteContentBackward: 0x0e, deleteContentForward: 0x153,
      insertLineBreak: 0x1c, insertParagraph: 0x1c
    }[event.inputType];
    event.preventDefault();
    if (scan) {
      key(scan, true);
      key(scan, false);
    } else if (event.inputType === 'insertText' && event.data) type(event.data);
  });
  keyboard.addEventListener('compositionend', event => {
    if (event.data) type(event.data);
    clear();
  });
  keyboard.addEventListener('input', event => { if (!event.isComposing) clear(); });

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
    event.preventDefault();
    if (!event.isPrimary) return;
    if (event.type === 'pointerdown') {
      if (document.activeElement !== keyboard) canvas.focus({ preventScroll: true });
      canvas.setPointerCapture(event.pointerId);
    }
    position(event);
    setButtons(event.buttons & 7);
  }

  for (const name of ['pointerdown', 'pointerup', 'pointermove']) canvas.addEventListener(name, onPointer);
  for (const name of ['pointercancel', 'lostpointercapture']) {
    canvas.addEventListener(name, event => { if (event.isPrimary) setButtons(0); });
  }
  canvas.addEventListener('contextmenu', event => event.preventDefault());
  canvas.addEventListener('wheel', event => {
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

  canvas.focus({ preventScroll: true });
  return release;
}
