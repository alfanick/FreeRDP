// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"io"
	"net"
	"os"
	"path/filepath"
	"sync"
	"syscall"
	"time"
)

const geoSocket = "freerdp-location.sock"

// GeoClue and rdp-location use a fixed per-user path. Never probe or replace
// another session's socket. Connecting to the private socket is itself a
// request for one fix, so only do it for a verified local consumer.
func forwardLocation(parent context.Context, desktop, dir string) func() {
	noop := func() {}
	if !desktopRuntime(desktop) || !desktopRuntime(dir) {
		return noop
	}
	name := filepath.Join(desktop, geoSocket)
	lock := filepath.Join(desktop, ".freerdp-location.lock")
	f, err := os.OpenFile(lock, os.O_CREATE|os.O_RDWR|syscall.O_NOFOLLOW|syscall.O_NONBLOCK, 0600)
	if err != nil {
		return noop
	}
	if syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		f.Close()
		return noop
	}
	st, err := f.Stat()
	if err != nil || !private(st) || !st.Mode().IsRegular() || st.Size() != 0 || st.Sys().(*syscall.Stat_t).Nlink != 1 {
		f.Close()
		return noop
	}
	release := func() {
		if here, e := os.Lstat(lock); e == nil && os.SameFile(st, here) {
			os.Remove(lock)
		}
		f.Close()
	}
	ln, err := net.ListenUnix("unix", &net.UnixAddr{Name: name, Net: "unix"})
	if err != nil {
		release()
		return noop
	}
	if os.Chmod(name, 0600) != nil {
		ln.Close()
		release()
		return noop
	}
	ctx, cancel := context.WithCancel(parent)
	slots := make(chan struct{}, 4)
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			c, e := ln.AcceptUnix()
			if e != nil {
				return
			}
			select {
			case slots <- struct{}{}:
				wg.Add(1)
				go func() {
					defer wg.Done()
					defer func() { <-slots }()
					defer c.Close()
					locationRequest(ctx, c, filepath.Join(dir, geoSocket))
				}()
			default:
				c.Close()
			}
		}
	}()
	return func() {
		cancel()
		ln.Close()
		wg.Wait()
		release()
	}
}

func desktopRuntime(path string) bool {
	st, err := os.Lstat(path)
	return err == nil && filepath.IsAbs(path) && st.IsDir() && private(st)
}

func locationRequest(parent context.Context, c *net.UnixConn, path string) {
	raw, err := c.SyscallConn()
	if err != nil {
		return
	}
	var peer *syscall.Ucred
	if raw.Control(func(fd uintptr) {
		peer, _ = syscall.GetsockoptUcred(int(fd), syscall.SOL_SOCKET, syscall.SO_PEERCRED)
	}) != nil || peer == nil || peer.Uid != uint32(os.Getuid()) {
		return
	}
	st, err := os.Lstat(path)
	if err != nil || !private(st) || st.Mode()&os.ModeSocket == 0 {
		return
	}
	ctx, cancel := context.WithTimeout(parent, 20*time.Second)
	defer cancel()
	var d net.Dialer
	up, err := d.DialContext(ctx, "unix", path)
	if err != nil {
		return
	}
	defer up.Close()
	stop := context.AfterFunc(ctx, func() { up.Close(); c.Close() })
	defer stop()
	go func() {
		var b [1]byte
		c.Read(b[:])
		cancel()
	}()
	io.Copy(c, io.LimitReader(up, 1024))
}
