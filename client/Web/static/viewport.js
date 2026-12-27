// SPDX-License-Identifier: Apache-2.0
// Keep fitting the canvas during browser UI animations. Only settled changes
// should cause a modeset on the physical desktop.
export function viewportController(viewport, canvas, keyboard, send) {
  const vv = window.visualViewport;
  const panel = document.getElementById('key-panel');
  const mobile = navigator.maxTouchPoints > 0 || matchMedia('(any-pointer: coarse)').matches;
  let timer, observer, stopped = false, active = false, firstFrameAt = 0;
  let requested, lastWidth = 0, lastHeight = 0, changedAt = performance.now();
  const initial = changedAt;
  let requestedCssWidth = 0, keyboardUntil = 0, trackpadBounds;

  function measure() {
    const zoom = vv && Math.abs(vv.scale - 1) > 0.01;
    const visible = vv && !zoom && vv.width > 0 && vv.height > 0;
    const w = visible ? vv.width : window.innerWidth;
    const h = visible ? vv.height : window.innerHeight;
    if (lastWidth !== w || lastHeight !== h) {
      changedAt = performance.now();
      lastWidth = w;
      lastHeight = h;
    }
    // Only the browser's viewport determines the remote size. Reserve
    // space for our keyboard locally and keep its input above a native one.
    const scale = Math.min(devicePixelRatio || 1, 8192 / Math.max(w, h),
      Math.sqrt(3840 * 2160 / (w * h)));
    const size = [w, h].map(d => Math.max(200, 2 * Math.round(d * scale / 2)));
    const native = !!requested && keyboard.inputMode === 'text' && document.activeElement === keyboard &&
      Math.abs(size[0] - requested[0]) <= 2 &&
      (h < window.innerHeight * 0.8 || size[1] < requested[1] * 0.8);
    // The first trackpad click briefly focuses a real editor. Keep a small
    // accessory row from shrinking the picture or moving the pointer target.
    // A full keyboard, split view or rotation still gets a fresh fit.
    const open = panel.classList.contains('open');
    if (trackpadBounds && (open || zoom || Math.abs(trackpadBounds.width - w) > 1 ||
        Math.abs(trackpadBounds.height - h) > 100 ||
        (document.activeElement !== keyboard && performance.now() >= keyboardUntil)))
      trackpadBounds = null;
    const hold = trackpadBounds && h < trackpadBounds.height;
    let available = hold ? trackpadBounds.height : h;
    if (open) {
      panel.classList.toggle('native', native);
      panel.style.bottom = Math.max(0, window.innerHeight - h - (visible ? vv.offsetTop : 0)) + 'px';
      available = Math.max(1, h - panel.getBoundingClientRect().height);
    }
    // Fixed inset:0 can still describe the layout viewport under iPadOS
    // browser controls. Pointer coordinates use the resulting canvas bounds.
    viewport.style.width = w + 'px';
    viewport.style.height = available + 'px';
    viewport.style.left = (visible ? vv.offsetLeft : 0) + 'px';
    viewport.style.top = (visible && !hold ? vv.offsetTop : 0) + 'px';
    if (canvas.width && canvas.height && w > 0 && h > 0) {
      const ratio = Math.min(w / canvas.width, available / canvas.height);
      canvas.style.width = canvas.width * ratio + 'px';
      canvas.style.height = canvas.height * ratio + 'px';
    }
    return zoom || native || w < 1 || h < 1 || document.hidden ? null : size;
  }

  function resize(event) {
    if (stopped) return;
    if (mobile && active && event?.type === 'focus' && keyboard.parentElement?.id === 'surface')
      trackpadBounds = { width: lastWidth, height: lastHeight };
    // On iPadOS blur can precede keyboard dismissal by hundreds of ms.
    // The suggestion bar also changes the height by much less than 20%.
    // Keep fitting locally through both, including when the pixel budget
    // changes the effective DPR. Rotation and split view change CSS width.
    if (mobile && event?.type === 'blur' && keyboard.inputMode === 'text')
      keyboardUntil = performance.now() + 1800;
    const size = measure();
    clearTimeout(timer);
    if (!size || !active || size.every((v, i) => requested[i] === v)) return;
    const sameWidth = mobile && Math.abs(lastWidth - requestedCssWidth) <= 1 &&
      !document.fullscreenElement && !document.webkitFullscreenElement;
    // The native trackpad editor can show the iPad accessory bar even
    // while the on-screen keyboard panel stays closed.
    if (sameWidth && (panel.classList.contains('open') ||
        (keyboard.inputMode === 'text' && document.activeElement === keyboard))) return;
    const toolbar = mobile && Math.abs(size[0] - requested[0]) <= 2 &&
      Math.abs(size[1] - requested[1]) <= 100 * devicePixelRatio &&
      !document.fullscreenElement && !document.webkitFullscreenElement;
    // On iPad the first paint can itself hide part of the browser chrome.
    // Avoid racing the desktop's initial monitor configuration and focus.
    const deadline = toolbar ? Math.max(changedAt + 1400, firstFrameAt + 3500) : changedAt + 400;
    const wait = Math.max(deadline, sameWidth ? keyboardUntil : 0) - performance.now();
    if (wait > 0) {
      timer = setTimeout(resize, Math.ceil(wait));
      return;
    }
    requestedCssWidth = lastWidth;
    requested = size;
    send(...size);
  }

  const events = [[window, 'resize'], [window, 'orientationchange'], [vv, 'resize'],
    [vv, 'scroll'], [keyboard, 'focus'], [keyboard, 'blur'], [document, 'visibilitychange'],
    [document, 'fullscreenchange'], [document, 'webkitfullscreenchange']];
  for (const [target, event] of events) target?.addEventListener(event, resize);
  if (window.ResizeObserver) {
    observer = new ResizeObserver(resize);
    observer.observe(document.documentElement);
    observer.observe(panel);
  }
  return {
    async initialSize() {
      // The first reported iPad height is often short-lived. Coalesce
      // toolbar changes while codec probes and the module download run.
      while (!stopped) {
        const size = measure();
        const now = performance.now();
        if (size && (!mobile || now - initial >= 2400 ||
            (now - initial >= 1100 && now - changedAt >= 350))) {
          requestedCssWidth = lastWidth;
          requested = size;
          return size;
        }
        await new Promise(resolve => setTimeout(resolve, 50));
      }
    },
    connected() {
      firstFrameAt = performance.now();
      active = true;
      resize();
    },
    fit: measure,
    close() {
      stopped = true;
      clearTimeout(timer);
      observer?.disconnect();
      for (const [target, event] of events) target?.removeEventListener(event, resize);
    }
  };
}
