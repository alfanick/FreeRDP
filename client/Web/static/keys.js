// SPDX-License-Identifier: Apache-2.0
// US labels for physical scan codes. The remote layout interprets the chord.
const symbols = {
  Backquote: '`~', Minus: '-_', Equal: '=+', BracketLeft: '[{', BracketRight: ']}',
  Backslash: '\\|', Semicolon: ';:', Quote: "'\"", Comma: ',<', Period: '.>', Slash: '/?'
};
const labels = {
  Escape: 'Esc', Tab: 'Tab', Backspace: '⌫', Enter: '↵', Delete: 'Del',
  ShiftLeft: '⇧', ControlLeft: 'Ctrl', AltLeft: 'Alt', MetaLeft: 'Super', Space: 'Space',
  ArrowLeft: '←', ArrowUp: '↑', ArrowDown: '↓', ArrowRight: '→', Close: '✕'
};
const modifiers = ['ShiftLeft', 'ControlLeft', 'AltLeft', 'MetaLeft'];
const letters = text => Array.from(text, char => 'Key' + char);
const punctuation = Object.keys(symbols);
const rows = [
  ['Escape', ...Array.from('1234567890', n => 'Digit' + n), 'Minus', 'Equal', 'Backspace'],
  ['Tab', ...letters('QWERTYUIOP'), 'BracketLeft', 'BracketRight', 'Backslash'],
  ['Backquote', ...letters('ASDFGHJKL'), 'Semicolon', 'Quote', 'Enter'],
  ['ShiftLeft', ...letters('ZXCVBNM'), 'Comma', 'Period', 'Slash', 'ArrowUp', 'Delete'],
  punctuation, // A dedicated punctuation row on narrow screens.
  ['ControlLeft', 'AltLeft', 'MetaLeft', 'Space', 'ArrowLeft', 'ArrowDown', 'ArrowRight', 'Close']
];

function label(code, shifted) {
  if (code in labels) return labels[code];
  if (code in symbols) return symbols[code][Number(shifted)];
  if (code.startsWith('Digit')) return shifted ? ')!@#$%^&*('[code[5]] : code[5];
  return shifted ? code[3] : code[3].toLowerCase();
}

// One-shot modifiers never send a key-down on their own. This also allows
// Ctrl+Shift+V and similar chords without relying on simultaneous touches.
export function createKeys(container, send, close) {
  const armed = new Set();
  const buttons = [];
  function update() {
    for (const button of buttons) {
      const code = button.dataset.code;
      const text = label(code, armed.has('ShiftLeft'));
      if (button.textContent !== text) button.textContent = text;
      if (modifiers.includes(code)) button.setAttribute('aria-pressed', String(armed.has(code)));
    }
  }
  function reset() {
    if (!armed.size) return;
    armed.clear();
    update();
  }

  for (const codes of rows) {
    const row = document.createElement('div');
    if (codes === punctuation) row.className = 'symbols';
    for (const code of codes) {
      const button = document.createElement('button');
      button.type = 'button';
      button.dataset.code = code;
      if (code in symbols) button.className = 'punctuation';
      if (code in labels) {
        button.className = 'special';
        const name = code === 'Close' ? 'Close keyboard' :
          code.replace('Arrow', 'Arrow ').replace(/(Shift|Alt|Control|Meta)Left/, '$1');
        button.setAttribute('aria-label', name);
      }
      button.addEventListener('click', () => {
        if (modifiers.includes(code)) {
          if (!armed.delete(code)) armed.add(code);
          update();
          return;
        }
        const chord = [...armed];
        reset();
        if (code === 'Close') close();
        else send(code, chord);
      });
      buttons.push(button);
      row.append(button);
    }
    container.append(row);
  }
  // Cancelling mousedown retains the desktop input's focus. Cancelling
  // pointerdown also suppresses WebKit's click after a touch.
  container.addEventListener('mousedown', event => event.preventDefault());
  update();
  return reset;
}
