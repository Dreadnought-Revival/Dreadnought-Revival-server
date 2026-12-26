package agent

// Wine is one pinned GE-Proton release, checked against its published SHA-512,
// and a prefix of the agent's own.

import (
	"context"
	"crypto/sha512"
	"encoding/hex"
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"
)

const (
	WineName   = "GE-Proton11-14-x86_64"
	wineURL    = "https://github.com/GloriousEggroll/proton-ge-custom/releases/download/GE-Proton11-14/" + WineName + ".tar.gz"
	wineSHA512 = "047fe613ad000f6fac0b6795350680edc7dd78790ee1a588bb8ff2705317186acbe43736fc7a8dbf8dabc59ed64d8177a35c5f713d0104d25d40c08b318960de"
)

func wineDir(dir string) string { return filepath.Join(dir, "wine", WineName) }
func wineExe(dir string) string { return filepath.Join(wineDir(dir), "files", "bin", "wine") }
func prefixDir(dir string) string {
	return filepath.Join(dir, "prefix")
}

func wineInstalled(dir string) bool {
	raw, err := os.ReadFile(filepath.Join(dir, "wine", ".verified"))
	if err != nil || strings.TrimSpace(string(raw)) != wineSHA512 {
		return false
	}
	_, err = os.Stat(wineExe(dir))
	return err == nil
}

// installWine unpacks the release. archive "" downloads it.
func installWine(ctx context.Context, dir, archive string, out io.Writer) error {
	if wineInstalled(dir) {
		return nil
	}
	work := filepath.Join(dir, "wine")
	if err := os.MkdirAll(work, 0o700); err != nil {
		return err
	}
	if archive == "" {
		archive = filepath.Join(work, WineName+".tar.gz")
		if sum, err := fileSHA512(archive); err != nil || sum != wineSHA512 {
			fmt.Fprintf(out, "Downloading %s (about 600 MB) from its GitHub release page ...\n", WineName)
			if err := download(ctx, wineURL, archive); err != nil {
				return fmt.Errorf("download Wine: %w (or pass --wine-archive FILE)", err)
			}
		}
	}
	sum, err := fileSHA512(archive)
	if err != nil {
		return err
	}
	if sum != wineSHA512 {
		return fmt.Errorf("%s does not have the pinned checksum; not used", archive)
	}
	fmt.Fprintln(out, "Unpacking Wine ...")
	_ = os.RemoveAll(wineDir(dir))
	cmd := exec.CommandContext(ctx, "tar", "-xzf", archive, "-C", work)
	if msg, err := cmd.CombinedOutput(); err != nil {
		return fmt.Errorf("unpack Wine: %v: %s", err, clip(string(msg), 300))
	}
	if _, err := os.Stat(wineExe(dir)); err != nil {
		return fmt.Errorf("unpack Wine: %w", err)
	}
	return os.WriteFile(filepath.Join(work, ".verified"), []byte(wineSHA512+"\n"), 0o600)
}

func fileSHA512(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer func() { _ = f.Close() }()
	h := sha512.New()
	if _, err := io.Copy(h, f); err != nil {
		return "", err
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

func download(ctx context.Context, url, path string) error {
	ctx, cancel := context.WithTimeout(ctx, 30*time.Minute)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, url, nil)
	if err != nil {
		return err
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		return err
	}
	defer func() { _ = resp.Body.Close() }()
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("%s answered %d", url, resp.StatusCode)
	}
	f, err := os.OpenFile(path+".part", os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	_, err = io.Copy(f, io.LimitReader(resp.Body, 2<<30))
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return err
	}
	return os.Rename(path+".part", path)
}

// setWineEnv points this process (and so every battle server it starts) at the
// agent's Wine and prefix, with fsync, as run/wine-ge.sh does on the server.
func setWineEnv(dir string) {
	w := wineDir(dir)
	for k, v := range map[string]string{
		"WINEFSYNC":       "1",
		"LD_LIBRARY_PATH": w + "/files/lib/x86_64-linux-gnu:" + w + "/files/lib/i386-linux-gnu",
		"WINEDLLPATH":     w + "/files/lib/vkd3d:" + w + "/files/lib/wine",
		"WINEPREFIX":      prefixDir(dir),
		"GAME_WINEPREFIX": prefixDir(dir),
		"WINESERVER":      w + "/files/bin/wineserver",
	} {
		_ = os.Setenv(k, v)
	}
}

// makePrefix creates the Wine prefix once. Needs a display.
func makePrefix(ctx context.Context, dir string, out io.Writer) error {
	done := filepath.Join(prefixDir(dir), ".dn-ready")
	if _, err := os.Stat(done); err == nil {
		return nil
	}
	fmt.Fprintln(out, "Creating the Wine prefix (a few minutes) ...")
	ctx, cancel := context.WithTimeout(ctx, 15*time.Minute)
	defer cancel()
	cmd := exec.CommandContext(ctx, wineExe(dir), "wineboot", "--init")
	// mscoree/mshtml: no .NET or browser engine installers.
	cmd.Env = append(os.Environ(), "WINEDEBUG=-all", "WINEDLLOVERRIDES=mscoree,mshtml=")
	logFile, err := os.Create(filepath.Join(dir, "logs", "wineboot.log"))
	if err != nil {
		return err
	}
	defer func() { _ = logFile.Close() }()
	cmd.Stdout, cmd.Stderr = logFile, logFile
	cmd.WaitDelay = 10 * time.Second
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("wineboot: %w (see logs/wineboot.log)", err)
	}
	wait := exec.CommandContext(ctx, filepath.Join(wineDir(dir), "files", "bin", "wineserver"), "-w")
	wait.Env = os.Environ()
	wait.WaitDelay = 5 * time.Second
	_ = wait.Run()
	return os.WriteFile(done, nil, 0o600)
}
