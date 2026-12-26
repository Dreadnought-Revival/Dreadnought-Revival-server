package agent

// The game's embedded browser aborts without an X display, so the agent starts
// its own Xvfb unless the owner names a display.

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"time"
)

// startDisplay sets GAME_DISPLAY and returns how to stop what it started.
func startDisplay(configured string) (stop func(), err error) {
	if configured != "" {
		_ = os.Setenv("DISPLAY", configured)
		_ = os.Setenv("GAME_DISPLAY", configured)
		return func() {}, nil
	}
	path, err := exec.LookPath("Xvfb")
	if err != nil {
		return nil, errors.New("Xvfb is not installed (apt install xvfb)")
	}
	for n := 90; n < 200; n++ {
		socket := fmt.Sprintf("/tmp/.X11-unix/X%d", n)
		if exists(socket) || exists(fmt.Sprintf("/tmp/.X%d-lock", n)) {
			continue
		}
		display := fmt.Sprintf(":%d", n)
		cmd := exec.Command(path, display, "-screen", "0", "1280x800x24", "-nolisten", "tcp")
		if err := cmd.Start(); err != nil {
			return nil, err
		}
		exited := make(chan struct{})
		go func() { _ = cmd.Wait(); close(exited) }()
		for i := 0; i < 50; i++ {
			select {
			case <-exited:
				i = 50
				continue
			case <-time.After(100 * time.Millisecond):
			}
			if exists(socket) {
				_ = os.Setenv("DISPLAY", display)
				_ = os.Setenv("GAME_DISPLAY", display)
				return func() {
					_ = cmd.Process.Signal(os.Interrupt)
					select {
					case <-exited:
					case <-time.After(5 * time.Second):
						_ = cmd.Process.Kill()
					}
				}, nil
			}
		}
		_ = cmd.Process.Kill()
	}
	return nil, errors.New("could not start Xvfb")
}

func exists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}
