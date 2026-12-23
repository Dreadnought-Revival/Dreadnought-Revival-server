//go:build !windows

// The Windows build is what players run, on Linux too (inside the game's Wine
// or Proton prefix). This file lets the program and its tests run natively.

package main

import (
	"os"
	"os/exec"
	"syscall"
)

const exeSuffix = ""

func guardChildren() error { return nil }

func configureChild(cmd *exec.Cmd, lowPriority bool) {
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
}

// killChild ends the service and what it started.
func killChild(cmd *exec.Cmd) {
	if cmd.Process != nil {
		if err := syscall.Kill(-cmd.Process.Pid, syscall.SIGKILL); err != nil {
			_ = cmd.Process.Kill()
		}
	}
}

func makeDirLink(target, link string) error { return os.Symlink(target, link) }

func pathsEqual(a, b string) bool { return a == b }

func lockData(path string) (func(), error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		_ = f.Close()
		return nil, err
	}
	return func() { _ = f.Close() }, nil
}
