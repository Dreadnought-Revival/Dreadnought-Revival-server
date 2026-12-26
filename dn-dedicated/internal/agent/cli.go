package agent

import (
	"context"
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"syscall"
)

const Usage = `dn-dedicated agent - host matches for the main server (Linux)

Usage:
  dn-dedicated agent setup   once: server, game folder, ports, your account
  dn-dedicated agent doctor  check the machine and run a test match
  dn-dedicated agent run     connect and host (the systemd unit runs this)
  dn-dedicated agent code    print this host's code and key fingerprint

  dn-dedicated agent manifest --game-dir DIR --mod-dll FILE --out DIR
                             operator: publish the file list and mod for hosts

Every command takes --dir (default $DN_HOST_DIR or ~/.local/share/dn-host).
`

func sha256Sum(b []byte) []byte {
	s := sha256.Sum256(b)
	return s[:]
}

// Main runs "dn-dedicated agent ...".
func Main(argv []string) error {
	if len(argv) == 0 {
		fmt.Fprint(os.Stderr, Usage)
		return errors.New("no agent command")
	}
	cmd, argv := argv[0], argv[1:]
	fs := flag.NewFlagSet("agent "+cmd, flag.ContinueOnError)
	dir := fs.String("dir", DefaultDir(), "the agent's data directory")
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer cancel()
	if cmd == "manifest" {
		gameDir := fs.String("game-dir", "", "the game folder")
		modDLL := fs.String("mod-dll", "", "the mod DLL hosts must run")
		out := fs.String("out", "", "folder to write manifest.json and wer.dll to")
		if err := fs.Parse(argv); err != nil {
			return err
		}
		return writeManifest(*gameDir, *modDLL, *out, os.Stdout)
	}
	if runtime.GOOS != "linux" {
		return errors.New("the agent runs on Linux only")
	}
	switch cmd {
	case "setup":
		var f setupFlags
		fs.StringVar(&f.server, "server", "", "main server, host[:port]")
		fs.StringVar(&f.caFile, "ca", "", "the server's CA certificate file")
		fs.StringVar(&f.caSHA, "ca-sha256", "", "or its SHA-256 fingerprint, to download it")
		fs.StringVar(&f.gameDir, "game-dir", "", "your game folder")
		fs.StringVar(&f.ports, "ports", "", "UDP port range, e.g. 7800-7819")
		fs.IntVar(&f.max, "max-matches", -1, "most matches at once (0 = automatic)")
		fs.StringVar(&f.user, "account", "", "account name or email (the password is always asked)")
		fs.StringVar(&f.display, "display", "", "X display to use (default: the agent starts Xvfb)")
		fs.StringVar(&f.archive, "wine-archive", "", "already downloaded "+WineName+".tar.gz")
		fs.BoolVar(&f.skipDoctor, "skip-doctor", false, "do not run the checks now")
		fs.BoolVar(&f.allowMock, "allow-mock", false, "testing: no game, no Wine; matches only pretend")
		if err := fs.Parse(argv); err != nil {
			return err
		}
		f.dir = *dir
		return runSetup(ctx, f, os.Stdin, os.Stdout)
	case "doctor", "run":
		archive := fs.String("wine-archive", "", "already downloaded "+WineName+".tar.gz")
		allowMock := fs.Bool("allow-mock", false, "testing: no game, no Wine; matches only pretend")
		if err := fs.Parse(argv); err != nil {
			return err
		}
		if cmd == "doctor" {
			return runDoctor(ctx, *dir, *archive, *allowMock, os.Stdout)
		}
		return runAgent(ctx, *dir, *archive, *allowMock, os.Stdout)
	case "code":
		if err := fs.Parse(argv); err != nil {
			return err
		}
		key, err := loadKey(*dir, false)
		if err != nil {
			return err
		}
		raw := []byte(key.Public().(ed25519.PublicKey))
		fmt.Printf("code        %s\nfingerprint %s\n", ShortCode(raw), Fingerprint(raw))
		return nil
	}
	fmt.Fprint(os.Stderr, Usage)
	return fmt.Errorf("unknown agent command %q", cmd)
}

func writeManifest(gameDir, modDLL, out string, w io.Writer) error {
	if gameDir == "" || modDLL == "" || out == "" {
		return errors.New("--game-dir, --mod-dll and --out are needed")
	}
	root, err := GameRoot(gameDir)
	if err != nil {
		return err
	}
	fmt.Fprintf(w, "Reading %s ...\n", root)
	m, err := BuildManifest(root, modDLL)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(out, 0o750); err != nil {
		return err
	}
	if err := copyFile(modDLL, filepath.Join(out, "wer.dll.tmp")); err != nil {
		return err
	}
	if err := os.Rename(filepath.Join(out, "wer.dll.tmp"), filepath.Join(out, "wer.dll")); err != nil {
		return err
	}
	raw, err := json.MarshalIndent(m, "", " ")
	if err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(out, "manifest.json.tmp"), raw, 0o640); err != nil {
		return err
	}
	fmt.Fprintf(w, "%d files, mod DLL %s\n", len(m.Files), m.ModSHA256[:12])
	return os.Rename(filepath.Join(out, "manifest.json.tmp"), filepath.Join(out, "manifest.json"))
}
