package agent

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"encoding/pem"
	"io"
	"math/big"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

const testMatch = "0f8fad5b-d9cb-469f-a165-70867728950e"

func TestStartOrderIsBounded(t *testing.T) {
	good := Order{ID: "order-00000001", MatchID: testMatch, Map: "Highlands", Mode: "TDM", Port: 7800, TeamSize: 8, MaxPlayers: 16, TeamAI: "10"}
	m, err := checkStartOrder(good, 7800, 7810)
	if err != nil || m.Path != "/Game/Maps/MP/Highlands/MP_Highlands_P" {
		t.Fatal(m, err)
	}
	for name, change := range map[string]func(*Order){
		"id":         func(o *Order) { o.ID = "../x" },
		"match":      func(o *Order) { o.MatchID = "x -exec=quit" },
		"map":        func(o *Order) { o.Map = "/Game/Maps/Other" },
		"mode":       func(o *Order) { o.Mode = "TDM?listen" },
		"port low":   func(o *Order) { o.Port = 7799 },
		"port high":  func(o *Order) { o.Port = 7811 },
		"players":    func(o *Order) { o.MaxPlayers = 1000 },
		"fleet tier": func(o *Order) { o.FleetTier = 6 },
		"team size":  func(o *Order) { o.TeamSize = -1 },
		"team ai":    func(o *Order) { o.TeamAI = "1?" },
	} {
		o := good
		change(&o)
		if _, err := checkStartOrder(o, 7800, 7810); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}

func write(t *testing.T, path, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(content), 0o600); err != nil {
		t.Fatal(err)
	}
}

func TestManifestCheckAndMirror(t *testing.T) {
	game := t.TempDir()
	bin := filepath.Join(game, filepath.FromSlash(binaryDir))
	write(t, filepath.Join(bin, exeName), "exe")
	write(t, filepath.Join(game, "DreadGame/Content/a.pak"), "pak")
	// Not part of the game.
	write(t, filepath.Join(bin, "wer.dll"), "old mod")
	write(t, filepath.Join(bin, "wer.dll.bak-1"), "older mod")
	write(t, filepath.Join(bin, "dn_host_switch.txt"), "x")
	write(t, filepath.Join(game, "DreadGame/Saved/Logs/a.txt"), "x")
	mod := filepath.Join(t.TempDir(), "wer.dll")
	write(t, mod, "the server's mod")

	root, err := GameRoot(filepath.Join(bin, exeName))
	if err != nil || root != game {
		t.Fatal(root, err)
	}
	m, err := BuildManifest(game, mod)
	if err != nil {
		t.Fatal(err)
	}
	var paths []string
	for _, f := range m.Files {
		paths = append(paths, f.Path)
	}
	if strings.Join(paths, " ") != "DreadGame/Binaries/Win64/"+exeName+" DreadGame/Content/a.pak" {
		t.Fatalf("listed %v", paths)
	}
	if f := CheckFiles(game, m, openHashCache("")); !f.OK() {
		t.Fatalf("own files differ: %+v", f)
	}

	dst := filepath.Join(t.TempDir(), "game")
	exe, err := buildMirror(game, dst, mod, m)
	if err != nil {
		t.Fatal(err)
	}
	got, _ := os.ReadFile(filepath.Join(filepath.Dir(exe), "wer.dll"))
	original, _ := os.ReadFile(filepath.Join(bin, "wer.dll"))
	if string(got) != "the server's mod" || string(original) != "old mod" {
		t.Fatalf("mirror %q, original %q", got, original)
	}
	if st, err := os.Lstat(exe); err != nil || st.Mode()&os.ModeSymlink == 0 {
		t.Fatal("the exe is not a link")
	}
	if _, err := os.Lstat(filepath.Join(filepath.Dir(exe), "dn_host_switch.txt")); err == nil {
		t.Fatal("a file outside the list is in the mirror")
	}
	if _, err := buildMirror(game, filepath.Join(game, "mirror"), mod, m); err == nil {
		t.Fatal("mirror inside the game folder")
	}
	write(t, mod, "another mod")
	if _, err := buildMirror(game, dst, mod, m); err == nil {
		t.Fatal("mod with another checksum taken")
	}

	write(t, filepath.Join(game, "DreadGame/Content/a.pak"), "changed")
	if f := CheckFiles(game, m, openHashCache("")); f.Changed != 1 || f.OK() {
		t.Fatalf("%+v", f)
	}
	_ = os.Remove(filepath.Join(game, "DreadGame/Content/a.pak"))
	if f := CheckFiles(game, m, openHashCache("")); f.Missing != 1 {
		t.Fatalf("%+v", f)
	}

	for _, bad := range []string{"../../etc/passwd", "/etc/passwd", `a\b`, "DreadGame/Binaries/Win64/wer.dll"} {
		raw := `{"mod_sha256":"` + strings.Repeat("a", 64) + `","files":[{"path":` + quote(bad) + `,"size":1,"sha256":"x"}]}`
		if _, err := ParseManifest([]byte(raw)); err == nil {
			t.Errorf("manifest path %q accepted", bad)
		}
	}
}

func quote(s string) string { return `"` + strings.ReplaceAll(s, `\`, `\\`) + `"` }

func TestRelayForwardsOnlyThisMatch(t *testing.T) {
	var sent []BattleRequest
	rel, err := startRelay("order-00000001", testMatch, func(_ context.Context, req BattleRequest) (int, []byte, string, error) {
		sent = append(sent, req)
		return 200, []byte("ok"), "text/plain", nil
	}, t.Logf)
	if err != nil {
		t.Fatal(err)
	}
	defer rel.Close()
	get := func(path string) int {
		resp, err := http.Get("http://" + rel.addr + path)
		if err != nil {
			t.Fatal(err)
		}
		_, _ = io.Copy(io.Discard, resp.Body)
		_ = resp.Body.Close()
		return resp.StatusCode
	}
	for path, want := range map[string]int{
		"/battle/result?match=" + testMatch:         200,
		"/battle/result?match=" + testMatch + "-r2": 200,
		"/battle/tune":                              200,
		"/battle/result?match=other":                404,
		"/battle/result?match=" + testMatch + "-rx": 404,
		"/battle/loadout?pid=1":                     404,
		"/admin/api/players?match=" + testMatch:     404,
		"/hostagent/enroll":                         404,
		"/battle/../admin/api/players":              404,
	} {
		if got := get(path); got != want {
			t.Errorf("%s: %d, want %d", path, got, want)
		}
	}
	if len(sent) != 3 {
		t.Fatalf("%d calls forwarded", len(sent))
	}
	if resp, err := http.Post("http://"+rel.addr+"/battle/tune", "text/plain", nil); err != nil || resp.StatusCode != 404 {
		t.Fatal("a POST was forwarded")
	}
}

func TestPinnedCA(t *testing.T) {
	cert := func() []byte {
		key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
		if err != nil {
			t.Fatal(err)
		}
		tpl := &x509.Certificate{SerialNumber: big.NewInt(1), Subject: pkix.Name{CommonName: "test"}, NotAfter: time.Now().Add(time.Hour), IsCA: true}
		der, err := x509.CreateCertificate(rand.Reader, tpl, tpl, &key.PublicKey, key)
		if err != nil {
			t.Fatal(err)
		}
		return pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	}
	a, b := cert(), cert()
	block, _ := pem.Decode(a)
	sum := hex.EncodeToString(sha256Sum(block.Bytes))
	if _, err := pinnedCA(a, sum); err != nil {
		t.Fatal(err)
	}
	if _, err := pinnedCA(b, sum); err == nil {
		t.Fatal("another certificate accepted")
	}
	if _, err := pinnedCA(append(append([]byte{}, a...), b...), sum); err == nil {
		t.Fatal("a second certificate slipped in")
	}
}
