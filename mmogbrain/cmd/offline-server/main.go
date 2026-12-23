// offline-server runs the private server on a player's own PC, so they can play
// with bots when the server cannot be reached. It starts the ordinary services
// (mmogbrain and dn-dedicated, shipped beside it) on 127.0.0.1 only, with its
// own certificates and secrets, and hands the launcher a sign-in for a local
// profile. Offline progress stays on the PC: nothing is sent anywhere.
//
//	offline-server run -data DIR -game EXE [-package DIR] [-save FILE] [-name NAME]
//	offline-server new-profile -data DIR
//
// "run" writes one JSON line per event to stdout ({"event":"ready",...} or
// {"event":"error",...}) and stops when stdin closes or says "stop", so it
// never outlives the launcher that started it.
//
// The same Windows build runs on Linux, inside the game's Wine or Proton
// prefix; the few differences are in the _windows.go / _unix.go files.
package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

func main() {
	out := json.NewEncoder(os.Stdout)
	if err := run(os.Args[1:], os.Stdin, out); err != nil {
		_ = out.Encode(event{Event: "error", Error: err.Error()})
		os.Exit(1)
	}
}

// event is one line of the protocol with the launcher.
type event struct {
	Event         string `json:"event"`
	Error         string `json:"error,omitempty"`
	GatewayHost   string `json:"gateway_host,omitempty"`
	GatewayPort   string `json:"gateway_port,omitempty"`
	FirmamentHost string `json:"firmament_host,omitempty"`
	FirmamentPort string `json:"firmament_port,omitempty"`
	HTTP          string `json:"http,omitempty"`
	Token         string `json:"token,omitempty"`
	Username      string `json:"username,omitempty"`
	CACert        string `json:"ca_cert,omitempty"`
	Profile       string `json:"profile,omitempty"`
	SaveDate      string `json:"save_date,omitempty"`
}

type options struct {
	data, pkg, game, save, name string
}

func run(args []string, stdin io.Reader, out *json.Encoder) error {
	if len(args) == 0 {
		return errors.New("usage: offline-server run|new-profile -data DIR ...")
	}
	var o options
	fs := flag.NewFlagSet(args[0], flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	fs.StringVar(&o.data, "data", "", "folder for this PC's offline data")
	fs.StringVar(&o.pkg, "package", "", "offline package folder (default: the folder of this program)")
	fs.StringVar(&o.game, "game", "", "the game's DreadGame-Win64-Shipping.exe")
	fs.StringVar(&o.save, "save", "", "play with this copy of a server save (default: the local profile)")
	fs.StringVar(&o.name, "name", "", "captain name of a new local profile")
	if err := fs.Parse(args[1:]); err != nil {
		return err
	}
	if o.data == "" {
		return errors.New("-data is required")
	}
	data, err := filepath.Abs(o.data)
	if err != nil {
		return err
	}
	o.data = data

	switch args[0] {
	case "new-profile":
		if err := removeLocalProfile(o.data); err != nil {
			return err
		}
		return out.Encode(event{Event: "done"})
	case "run":
	default:
		return fmt.Errorf("unknown command %q", args[0])
	}

	if o.game == "" {
		return errors.New("-game is required")
	}
	if o.pkg == "" {
		exe, err := os.Executable()
		if err != nil {
			return err
		}
		o.pkg = filepath.Dir(exe)
	}
	if o.pkg, err = filepath.Abs(o.pkg); err != nil {
		return err
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	// Stop when told to, or when the launcher that holds our stdin goes away.
	go func() {
		lines := bufio.NewScanner(stdin)
		for lines.Scan() {
			if strings.TrimSpace(lines.Text()) == "stop" {
				break
			}
		}
		cancel()
	}()
	signals := make(chan os.Signal, 1)
	signal.Notify(signals, os.Interrupt, syscall.SIGTERM)
	go func() {
		<-signals
		cancel()
	}()

	stack, ready, err := startOffline(ctx, o)
	if err != nil {
		if ctx.Err() != nil {
			return out.Encode(event{Event: "stopped"})
		}
		return err
	}
	defer stack.stop(10 * time.Second)
	if err := out.Encode(ready); err != nil {
		return err
	}
	select {
	case <-ctx.Done():
	case name := <-stack.exited:
		return fmt.Errorf("%s stopped unexpectedly, see the logs in %s", name, filepath.Join(o.data, "logs"))
	}
	stack.stop(10 * time.Second)
	return out.Encode(event{Event: "stopped"})
}
