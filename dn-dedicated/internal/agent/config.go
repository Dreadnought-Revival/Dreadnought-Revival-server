package agent

// The data directory holds everything the agent keeps: config.json, host.key,
// the server's CA, the file list, the Wine release and prefix, a folder of
// links to the game files, and the battle logs.

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"os"
	"path/filepath"
)

// The names the server's certificate carries: the agent dials the address the
// operator gave and checks the certificate for these.
const (
	DefaultServerName = "mmog.greybox.sixfoot.live"
	DefaultAuthName   = "profile-api.prod.greybox.sixfoot.live"
)

type Config struct {
	Server     string `json:"server"` // address:port of the main server
	ServerName string `json:"server_name"`
	AuthName   string `json:"auth_name"`
	GameDir    string `json:"game_dir"` // the owner's game folder; only read
	PortStart  int    `json:"port_start"`
	PortEnd    int    `json:"port_end"`
	MaxMatches int    `json:"max_matches"` // 0 = as many as the machine carries
	Display    string `json:"display"`     // "" = the agent starts its own Xvfb
}

// DefaultDir is $DN_HOST_DIR, else ~/.local/share/dn-host.
func DefaultDir() string {
	if d := os.Getenv("DN_HOST_DIR"); d != "" {
		return d
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return "dn-host"
	}
	return filepath.Join(home, ".local", "share", "dn-host")
}

func (c *Config) check() error {
	if c.ServerName == "" {
		c.ServerName = DefaultServerName
	}
	if c.AuthName == "" {
		c.AuthName = DefaultAuthName
	}
	switch {
	case c.Server == "":
		return errors.New("no server address")
	case c.GameDir == "":
		return errors.New("no game folder")
	case c.PortStart < 1024 || c.PortEnd > 65535 || c.PortEnd < c.PortStart || c.PortEnd-c.PortStart > 500:
		return errors.New("port range must be within 1024-65535, at most 500 ports")
	case c.MaxMatches < 0 || c.MaxMatches > 100:
		return errors.New("match limit must be 0 to 100")
	}
	return nil
}

func LoadConfig(dir string) (Config, error) {
	var c Config
	raw, err := os.ReadFile(filepath.Join(dir, "config.json"))
	if err != nil {
		return c, fmt.Errorf("not set up (run \"dn-dedicated agent setup\"): %w", err)
	}
	if err := json.Unmarshal(raw, &c); err != nil {
		return c, fmt.Errorf("config.json: %w", err)
	}
	return c, c.check()
}

func saveJSON(path string, v any) error {
	raw, err := json.MarshalIndent(v, "", "  ")
	if err != nil {
		return err
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, raw, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

// loadKey reads host.key, or makes one (0600) when create is set.
func loadKey(dir string, create bool) (ed25519.PrivateKey, error) {
	path := filepath.Join(dir, "host.key")
	raw, err := os.ReadFile(path)
	if err == nil {
		block, _ := pem.Decode(raw)
		if block == nil {
			return nil, errors.New("host.key is not a PEM key")
		}
		k, err := x509.ParsePKCS8PrivateKey(block.Bytes)
		if err != nil {
			return nil, fmt.Errorf("host.key: %w", err)
		}
		key, ok := k.(ed25519.PrivateKey)
		if !ok {
			return nil, errors.New("host.key is not an Ed25519 key")
		}
		return key, nil
	}
	if !create || !os.IsNotExist(err) {
		return nil, fmt.Errorf("host.key: %w", err)
	}
	_, key, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		return nil, err
	}
	der, err := x509.MarshalPKCS8PrivateKey(key)
	if err != nil {
		return nil, err
	}
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return nil, err
	}
	defer func() { _ = f.Close() }()
	return key, pem.Encode(f, &pem.Block{Type: "PRIVATE KEY", Bytes: der})
}
