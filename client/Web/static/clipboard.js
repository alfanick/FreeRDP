// SPDX-License-Identifier: Apache-2.0
// CLIPRDR over the existing browser device framing. No focus polling,
// automatic pasting, keystroke synthesis, or clipboard history.
const OFFER = 32, PUT = 33, GET = 34, RESULT = 35, SENT = 36, CANCEL = 37, FAILED = 38, UNAVAILABLE = 39;
const types = ['text/plain', 'text/html', 'image/png'];
const limits = [64 << 10, 1 << 20, 8 << 20];
const utf8 = new TextEncoder(), decode = new TextDecoder('utf-8', { fatal: true });
const formatting = new Set(('b strong i em u s br code pre p blockquote ul ol li h1 h2 h3 h4 h5 h6 ' +
  'sub sup table thead tbody tfoot tr th td hr div').split(' '));
const omit = new Set(('script style title template link noscript iframe object embed video audio canvas ' +
  'svg math form input textarea select button').split(' '));
const empty = new Uint8Array();

// Parse in an inert template. Never insert clipboard nodes into the page.
// Rebuild markup using a small allowlist, no URLs, attributes or CSS.
function sanitize(html) {
  const template = document.createElement('template');
  template.innerHTML = html;
  let nodes = 0;
  const output = [];
  function visit(node, depth) {
    if (++nodes > 65536 || depth > 64) throw new Error();
    if (node.nodeType === 3) {
      output.push(node.data.replaceAll('&', '&amp;').replaceAll('<', '&lt;').replaceAll('>', '&gt;'));
      return;
    }
    const name = node.localName;
    if (node.nodeType !== 1 || node.namespaceURI !== 'http://www.w3.org/1999/xhtml' || omit.has(name)) return;
    const keep = formatting.has(name);
    if (keep) output.push('<' + name + '>');
    for (const child of node.childNodes) visit(child, depth + 1);
    if (keep && name !== 'br' && name !== 'hr') output.push('</' + name + '>');
  }
  for (const node of template.content.childNodes) visit(node, 0);
  return output.join('');
}

function validate(index, bytes) {
  if (bytes.length > limits[index]) throw new Error();
  if (index === 2) {
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    if (bytes.length < 45 || view.getUint32(0) !== 0x89504e47 || view.getUint32(4) !== 0x0d0a1a0a ||
        view.getUint32(8) !== 13 || view.getUint32(12) !== 0x49484452 ||
        view.getUint32(bytes.length - 12) !== 0 || view.getUint32(bytes.length - 8) !== 0x49454e44 ||
        view.getUint32(bytes.length - 4) !== 0xae426082) throw new Error();
    const w = view.getUint32(16), h = view.getUint32(20);
    if (!w || !h || w > 8192 || h > 8192 || w * h > 12 * 1024 * 1024) throw new Error();
    return bytes;
  }
  const value = decode.decode(bytes);
  if (value.includes('\0')) throw new Error();
  const normalized = utf8.encode(index === 1 ? sanitize(value) : value.replace(/\r\n?/g, '\n'));
  if (normalized.length > limits[index]) throw new Error();
  return normalized;
}

function bundle(parts) {
  const length = parts.reduce((n, b) => n + b.length, 12);
  if (length === 12) throw new Error();
  const bytes = new Uint8Array(length), view = new DataView(bytes.buffer);
  let pos = 12;
  parts.forEach((value, i) => {
    view.setUint32(4 * i, value.length, true);
    bytes.set(value, pos);
    pos += value.length;
  });
  return bytes;
}

function unpack(bytes, mask) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
  let pos = 12;
  const parts = types.map((type, i) => {
    const size = view.getUint32(4 * i, true);
    if (!!size !== !!(mask & (1 << i)) || pos + size > bytes.length) throw new Error();
    pos += size;
    return size ? validate(i, bytes.subarray(pos - size, pos)) : empty;
  });
  if (pos !== bytes.length) throw new Error();
  return parts;
}

async function readItem(item) {
  return Promise.all(types.map(async (type, i) => {
    if (!item.types.includes(type)) return empty;
    const blob = await item.getType(type);
    if (blob.size > limits[i]) throw new Error();
    return validate(i, new Uint8Array(await blob.arrayBuffer()));
  }));
}

export function createClipboard({ send, state, stats }) {
  let generation = 0, offered = 0, serial = 0, pending, dialog, closed = false;
  let sent = 0, received = 0;
  const status = (code, reason) => state('clipboard', code, reason);
  const active = op => !closed && !document.hidden && op === pending;

  function dismiss() {
    if (!dialog) return;
    dialog.querySelector('textarea').value = '';
    dialog.close();
    dialog.remove();
    dialog = undefined;
  }

  function finish(code = 'idle', reason) {
    const op = pending;
    pending = undefined;
    dismiss();
    if (op) {
      clearTimeout(op.timer);
      op.reject?.(new Error());
    }
    if (!closed) status(code, reason);
  }

  function done(op) {
    if (!active(op)) return;
    if (op.upload) sent++;
    else received++;
    stats?.({ clipboard_sent: sent, clipboard_received: received });
    finish('active', op.upload ? 'Copied to the desktop. Paste in the remote app.' : 'Copied to this device.');
  }

  function begin(upload) {
    if (closed || document.hidden || pending) return;
    if (!generation) {
      status('unavailable', 'The desktop clipboard is unavailable.');
      return;
    }
    if (!upload && !offered) {
      status('idle', 'Copy text or an image in the remote app first.');
      return;
    }
    serial = (serial + 1) >>> 0 || 1;
    const op = pending = { id: serial, upload };
    op.timer = setTimeout(() => {
      if (op !== pending) return;
      send(CANCEL, op.id, empty);
      finish('blocked', 'Clipboard transfer timed out. Try again.');
    }, 35000);
    status('starting', 'Copying…');
    return op;
  }

  function put(op, parts) {
    if (!active(op)) return;
    try {
      const bytes = bundle(parts);
      dismiss();
      if (!send(PUT, op.id, bytes)) throw new Error();
    } catch {
      finish('blocked', 'Choose text, formatted text or a PNG within the clipboard limits.');
    }
  }

  // Some browsers disallow programmatic clipboard access. A local dialog
  // keeps copy/paste separate from the remote keyboard and IME handlers.
  function manual(op, text = '') {
    if (!active(op)) return;
    if (!op.upload && !text) {
      finish('blocked', 'Allow clipboard access or copy plain text instead.');
      return;
    }
    const panel = dialog = document.createElement('dialog');
    panel.id = 'clipboard-manual';
    panel.setAttribute('aria-labelledby', 'clipboard-title');
    const title = document.createElement('strong');
    title.id = 'clipboard-title';
    title.textContent = op.upload ? 'Paste text for the desktop' : 'Copy text from the desktop';
    const field = document.createElement('textarea');
    field.setAttribute('aria-labelledby', title.id);
    field.autocomplete = field.autocapitalize = 'off';
    field.spellcheck = false;
    field.setAttribute('autocorrect', 'off');
    field.readOnly = !op.upload;
    field.value = text;
    const actions = document.createElement('div');
    const cancel = document.createElement('button'), submit = document.createElement('button');
    cancel.textContent = op.upload ? 'Cancel' : 'Done';
    submit.textContent = op.upload ? 'Send text' : 'Copy text';
    submit.hidden = !op.upload && !navigator.clipboard?.writeText;
    cancel.onclick = () => finish();
    panel.oncancel = event => { event.preventDefault(); finish(); };
    submit.onclick = async () => {
      if (!active(op)) return;
      if (op.upload) {
        try { put(op, [validate(0, utf8.encode(field.value)), empty, empty]); }
        catch { finish('blocked', 'Use up to 64 KiB of plain text.'); }
      } else {
        try {
          await navigator.clipboard.writeText(field.value);
          done(op);
        } catch {
          if (!active(op)) return;
          title.textContent = 'Select the text and use Copy';
          field.focus();
          field.select();
        }
      }
    };
    actions.append(cancel, submit);
    panel.append(title, field, actions);
    document.body.append(panel);
    panel.showModal();
    field.focus();
    if (!op.upload) field.select();
  }

  async function toDesktop() {
    const op = begin(true);
    if (!op) return;
    let item, text;
    try {
      if (navigator.clipboard?.read) [item] = await navigator.clipboard.read();
      else if (navigator.clipboard?.readText) text = await navigator.clipboard.readText();
      else return manual(op);
    } catch { return manual(op); }
    if (!active(op)) return;
    try {
      if (item) put(op, await readItem(item));
      else if (text) put(op, [validate(0, utf8.encode(text)), empty, empty]);
      else throw new Error();
    } catch {
      if (active(op)) finish('blocked', 'Choose up to 64 KiB of text, 1 MiB of HTML or an 8 MiB PNG.');
    }
  }

  async function fromDesktop() {
    const op = begin(false);
    if (!op) return;
    const next = new Promise((resolve, reject) => Object.assign(op, { resolve, reject }));
    let written;
    op.mask = offered;
    // WebKit requires write() in the original user gesture. Promise-backed
    // ClipboardItems let CLIPRDR fetch the data afterwards, on demand.
    if (navigator.clipboard?.write && typeof ClipboardItem === 'function') {
      const values = {};
      for (const i of [2, 1, 0]) {
        const type = types[i];
        if (ClipboardItem.supports && !ClipboardItem.supports(type)) op.mask &= ~(1 << i);
        if (!(op.mask & (1 << i))) continue;
        const value = next.then(parts => {
          if (!active(op) || !parts[i].length) throw new Error();
          return new Blob([parts[i]], { type });
        });
        // A browser may reject the write before consuming the promised data.
        value.catch(() => {});
        values[type] = value;
      }
      try {
        if (op.mask) written = navigator.clipboard.write([new ClipboardItem(values)]).then(() => true, () => false);
      } catch { /* Offer a local text copy instead. */ }
    }
    if (!written) op.mask &= 1;
    try {
      const request = new Uint8Array(5);
      new DataView(request.buffer).setUint32(0, generation, true);
      request[4] = op.mask;
      if (!op.mask || !send(GET, op.id, request)) op.reject(new Error());
      const parts = await next;
      if (!active(op)) return;
      if (await written) done(op);
      else manual(op, decode.decode(parts[0]));
    } catch {
      if (active(op)) finish('blocked', 'Copy supported content in the remote app and try again.');
    }
  }

  function receive(op, id, bytes) {
    if (closed) return;
    if (op === UNAVAILABLE) {
      generation = offered = 0;
      finish('unavailable', 'The desktop clipboard is unavailable.');
    } else if (op === OFFER && id && bytes.length === 1 && bytes[0] <= 7) {
      const changed = generation !== id;
      generation = id;
      offered = bytes[0];
      if (changed && !pending?.upload) finish();
    } else if (pending && active(pending) && id === pending.id) {
      if (op === FAILED) finish('blocked', 'Clipboard changed or unavailable. Copy again and retry.');
      else if (op === SENT && pending.upload) done(pending);
      else if (op === RESULT && !pending.upload) {
        try { pending.resolve(unpack(bytes, pending.mask)); }
        catch { pending.reject(new Error()); }
      }
    }
  }

  function stop() {
    if (closed) return;
    if (generation || pending) send(CANCEL, 0, empty);
    finish();
  }

  function close() {
    if (closed) return;
    closed = true;
    finish();
    offered = generation = 0;
  }

  return { receive, toDesktop, fromDesktop, stop, close };
}
