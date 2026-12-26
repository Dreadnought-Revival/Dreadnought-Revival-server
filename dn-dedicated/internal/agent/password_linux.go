package agent

import (
	"os"
	"os/signal"
	"syscall"
	"unsafe"
)

// noEcho turns the terminal's echo off and returns how to turn it back on.
// ok is false when in is not a terminal (the password then comes from a pipe).
func noEcho(in *os.File) (restore func(), ok bool) {
	var old syscall.Termios
	if _, _, errno := syscall.Syscall(syscall.SYS_IOCTL, in.Fd(), syscall.TCGETS, uintptr(unsafe.Pointer(&old))); errno != 0 {
		return func() {}, false
	}
	quiet := old
	quiet.Lflag &^= syscall.ECHO
	set := func(t *syscall.Termios) {
		_, _, _ = syscall.Syscall(syscall.SYS_IOCTL, in.Fd(), syscall.TCSETS, uintptr(unsafe.Pointer(t)))
	}
	set(&quiet)
	// Ctrl-C at the prompt must not leave the terminal silent.
	sig := make(chan os.Signal, 1)
	done := make(chan struct{})
	signal.Notify(sig, os.Interrupt, syscall.SIGTERM)
	go func() {
		select {
		case <-sig:
			set(&old)
			os.Exit(130)
		case <-done:
		}
	}()
	return func() {
		set(&old)
		signal.Stop(sig)
		close(done)
	}, true
}
