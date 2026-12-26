package agent

// "setup": where the server is, its certificate authority, the game folder,
// ports and limit; then the owner signs in once to their player account and
// the host's key is registered for the operator to approve.

import (
	"bufio"
	"context"
	"crypto/x509"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

type setupFlags struct {
	dir, server, caFile, caSHA, gameDir, ports, user, display, archive string
	max                                                                int
	skipDoctor, allowMock                                              bool
}

func runSetup(ctx context.Context, f setupFlags, in *os.File, out io.Writer) error {
	reader := bufio.NewReader(in)
	ask := func(prompt, have string) (string, error) {
		if have != "" {
			return have, nil
		}
		fmt.Fprintf(out, "%s: ", prompt)
		line, err := reader.ReadString('\n')
		if err != nil && line == "" {
			return "", err
		}
		return strings.TrimSpace(line), nil
	}
	if err := os.MkdirAll(filepath.Join(f.dir, "logs"), 0o700); err != nil {
		return err
	}
	old, _ := LoadConfig(f.dir)
	cfg := old

	var err error
	if cfg.Server, err = ask("Main server (address the operator gave you, host or host:port)", f.server); err != nil {
		return err
	}
	if _, _, err := net.SplitHostPort(cfg.Server); err != nil {
		cfg.Server = net.JoinHostPort(cfg.Server, "443")
	}
	dir, err := ask("Game folder (your own installation; it is only read)", f.gameDir)
	if err != nil {
		return err
	}
	if root, err := GameRoot(dir); err == nil {
		cfg.GameDir = root
	} else if f.allowMock {
		cfg.GameDir = dir
	} else {
		return err
	}
	ports, err := ask("UDP port range for matches, e.g. 7800-7819", f.ports)
	if err != nil {
		return err
	}
	lo, hi, ok := strings.Cut(ports, "-")
	cfg.PortStart, _ = strconv.Atoi(strings.TrimSpace(lo))
	cfg.PortEnd, _ = strconv.Atoi(strings.TrimSpace(hi))
	if !ok {
		cfg.PortEnd = cfg.PortStart
	}
	if f.max >= 0 {
		cfg.MaxMatches = f.max
	} else {
		s, err := ask("Most matches at once (empty or 0 = what the machine carries)", "")
		if err != nil {
			return err
		}
		cfg.MaxMatches, _ = strconv.Atoi(s)
	}
	cfg.Display = f.display
	if err := cfg.check(); err != nil {
		return err
	}

	ca, err := serverCA(ctx, f, cfg.Server, ask)
	if err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(f.dir, "ca.crt"), ca, 0o600); err != nil {
		return err
	}
	if err := saveJSON(filepath.Join(f.dir, "config.json"), cfg); err != nil {
		return err
	}
	key, err := loadKey(f.dir, true)
	if err != nil {
		return err
	}
	client, err := NewClient(cfg, key, ca)
	if err != nil {
		return err
	}

	fmt.Fprintln(out, "\nSign in with your own player account (name or email). This proves who runs the host.")
	fmt.Fprintln(out, "The password is sent once to the server's sign-in and is not stored.")
	user, err := ask("Account", f.user)
	if err != nil {
		return err
	}
	fmt.Fprint(out, "Password: ")
	restore, terminal := noEcho(in)
	line, err := reader.ReadString('\n')
	restore()
	if terminal {
		fmt.Fprintln(out)
	}
	if err != nil && line == "" {
		return errors.New("no password")
	}
	password := []byte(strings.TrimRight(line, "\r\n"))
	token, err := signIn(ctx, cfg, ca, user, password)
	clear(password)
	if err != nil {
		return err
	}

	a, err := newAgent(f.dir, out)
	if err != nil {
		return err
	}
	body, err := json.Marshal(a.info())
	if err != nil {
		return err
	}
	status, data, _, err := client.send(ctx, http.MethodPost, APIPrefix+"enroll", body, map[string]string{"Authorization": "Bearer " + token})
	if err != nil {
		return err
	}
	if status != http.StatusOK {
		return fmt.Errorf("the server refused the request: %w", apiError{status, string(data)})
	}
	var reply EnrollReply
	if err := json.Unmarshal(data, &reply); err != nil {
		return err
	}
	fmt.Fprintf(out, "\nRequest sent. Your host's code is  %s  (state: %s).\n", reply.Code, reply.State)
	fmt.Fprintln(out, "Tell the operator this code; the dashboard shows the same one. A request expires after 7 days.")
	if f.skipDoctor {
		return nil
	}
	fmt.Fprintln(out, "\nNow checking this machine ...")
	return runDoctor(ctx, f.dir, f.archive, f.allowMock, out)
}

// serverCA returns the server's certificate authority: from a file the
// operator gave, or downloaded and accepted only if it has the fingerprint
// the operator published.
func serverCA(ctx context.Context, f setupFlags, server string, ask func(string, string) (string, error)) ([]byte, error) {
	if f.caFile != "" {
		return os.ReadFile(f.caFile)
	}
	if have, err := os.ReadFile(filepath.Join(f.dir, "ca.crt")); err == nil && f.caSHA == "" {
		return have, nil
	}
	want, err := ask("SHA-256 fingerprint of the server's CA certificate (from the operator)", f.caSHA)
	if err != nil {
		return nil, err
	}
	want = strings.ToLower(strings.NewReplacer(":", "", " ", "").Replace(want))
	if len(want) != 64 {
		return nil, errors.New("a SHA-256 fingerprint is 64 hex digits")
	}
	host, _, err := net.SplitHostPort(server)
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithTimeout(ctx, 20*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, "http://"+host+"/dn/ca.crt", nil)
	if err != nil {
		return nil, err
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		return nil, fmt.Errorf("download the CA (or pass --ca FILE): %w", err)
	}
	defer func() { _ = resp.Body.Close() }()
	raw, err := io.ReadAll(io.LimitReader(resp.Body, 1<<16))
	if err != nil || resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("download the CA: answered %d (or pass --ca FILE)", resp.StatusCode)
	}
	return pinnedCA(raw, want)
}

// pinnedCA accepts exactly one certificate with the given fingerprint: a
// second one in the download would be trusted too.
func pinnedCA(raw []byte, want string) ([]byte, error) {
	block, rest := pem.Decode(raw)
	if block == nil || block.Type != "CERTIFICATE" || len(strings.TrimSpace(string(rest))) != 0 {
		return nil, errors.New("the download is not one certificate")
	}
	if _, err := x509.ParseCertificate(block.Bytes); err != nil {
		return nil, err
	}
	got := hex.EncodeToString(sha256Sum(block.Bytes))
	if got != want {
		return nil, fmt.Errorf("the CA's fingerprint is %s, not the one you gave: stopping", got)
	}
	return pem.EncodeToMemory(block), nil
}
