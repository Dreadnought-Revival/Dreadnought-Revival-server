//go:build !windows

package main

import (
	"os"
	"os/exec"
	"syscall"
)

// exitSelf ends mmogbrain the way stop-services.sh does.
func exitSelf() { _ = syscall.Kill(os.Getpid(), syscall.SIGTERM) }

// detachSession gives the command a session of its own.
func detachSession(cmd *exec.Cmd) { cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true} }
