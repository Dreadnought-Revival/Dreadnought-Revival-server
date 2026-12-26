package remotehost

import (
	"os"
	"path/filepath"
	"testing"
)

func TestGeoFromLocalFiles(t *testing.T) {
	dir := t.TempDir()
	country, provider := filepath.Join(dir, "c.csv"), filepath.Join(dir, "a.csv")
	_ = os.WriteFile(country, []byte("192.0.2.0,192.0.2.255,NL\n198.51.100.0,198.51.100.255,US\n"), 0o600)
	_ = os.WriteFile(provider, []byte("192.0.2.0,192.0.2.127,64500,Example Net\n"), 0o600)
	g := NewGeo(country, provider)
	if c, p := g.Lookup("192.0.2.10"); c != "NL" || p != "Example Net" {
		t.Errorf("%q %q", c, p)
	}
	if c, p := g.Lookup("192.0.2.200"); c != "NL" || p != "unknown" {
		t.Errorf("%q %q", c, p)
	}
	if c, p := NewGeo("", "").Lookup("192.0.2.10"); c != "unknown" || p != "unknown" {
		t.Errorf("%q %q", c, p)
	}
}
