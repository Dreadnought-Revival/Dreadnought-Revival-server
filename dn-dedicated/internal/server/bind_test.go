package server

import (
	"net"
	"slices"
	"strconv"
	"strings"
	"testing"
)

// Offline mode (mmogbrain/cmd/offline-server) sets DN_BIND_IP=127.0.0.1: the
// battle server must be told to listen there only. Unset, nothing changes.
func TestBindIPReachesTheCommandLine(t *testing.T) {
	cfg := LaunchConfig{Port: 7777, GameMode: "TDM"}
	multihome := func() []string {
		var found []string
		for _, a := range BuildArgs(cfg, "m") {
			if len(a) >= 11 && a[:11] == "-MULTIHOME=" {
				found = append(found, a)
			}
		}
		return found
	}
	for value, want := range map[string][]string{"": nil, "junk -exec": nil, "127.0.0.1": {"-MULTIHOME=127.0.0.1"}} {
		t.Setenv("DN_BIND_IP", value)
		if got := multihome(); !slices.Equal(got, want) {
			t.Errorf("DN_BIND_IP=%q: %v, want %v", value, got, want)
		}
	}
}

// The port check looks at the address the battle server will bind.
func TestPortCheckUsesBindIP(t *testing.T) {
	t.Setenv("DN_BIND_IP", "127.0.0.1")
	held, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer held.Close()
	_, p, _ := net.SplitHostPort(held.LocalAddr().String())
	port, _ := strconv.Atoi(p)
	if !portExclusivelyHeld(port) {
		t.Error("a held loopback port reads as free")
	}
}

// An offline battle server keeps its Saved folder apart from the player's own
// game; anything but a plain name stays off the command line.
func TestSavedDirSuffixReachesTheCommandLine(t *testing.T) {
	cfg := LaunchConfig{Port: 7777, GameMode: "TDM"}
	has := func() string {
		for _, a := range BuildArgs(cfg, "m") {
			if strings.HasPrefix(a, "-saveddirsuffix=") {
				return a
			}
		}
		return ""
	}
	for value, want := range map[string]string{
		"":             "",
		"OfflineHost":  "-saveddirsuffix=OfflineHost",
		`x -log=a.txt`: "",
		`..\x`:         "",
	} {
		t.Setenv("DN_SAVED_DIR_SUFFIX", value)
		if got := has(); got != want {
			t.Errorf("%q: %q", value, got)
		}
	}
}
