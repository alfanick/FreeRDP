// SPDX-License-Identifier: Apache-2.0
// Pthreads need a common epoch, but WebKit can recompute timeOrigin from
// wall time on every read (WebKit bug 258572). Even a 1 ms backward step
// can look like a peer timeout to RDP-UDP's unsigned elapsed-time checks.
// Sample the origin once per worker. Only the monotonic clock advances it.
addToLibrary({
  $webTimeOrigin: 'performance.timeOrigin',
  emscripten_get_now__deps: ['$webTimeOrigin'],
  emscripten_get_now: () => webTimeOrigin + performance.now()
});
