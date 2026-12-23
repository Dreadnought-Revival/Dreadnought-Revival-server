//go:build linux

package main

// The supervisor with the real services, built for Linux, around a game folder
// whose "game" is not one: everything but the battle server itself.
//
// It starts services, so it runs only where nothing else can be met:
//
//	unshare -n bash -c 'ip link set lo up; go test ./cmd/offline-server'

import (
	"bufio"
	"encoding/binary"
	"encoding/json"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

func goBuild(t *testing.T, dir, out string, env ...string) {
	t.Helper()
	cmd := exec.Command("go", "build", "-o", out, ".")
	cmd.Dir = dir
	cmd.Env = append(os.Environ(), env...)
	if msg, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("build %s: %v\n%s", dir, err, msg)
	}
}

// ownChildren lists the processes this test process started.
func ownChildren(t *testing.T) []int {
	t.Helper()
	files, err := filepath.Glob("/proc/self/task/*/children")
	if err != nil {
		t.Fatal(err)
	}
	var out []int
	for _, f := range files {
		raw, err := os.ReadFile(f)
		if err != nil {
			continue
		}
		for _, field := range strings.Fields(string(raw)) {
			if pid, err := strconv.Atoi(field); err == nil {
				out = append(out, pid)
			}
		}
	}
	return out
}

// listeners returns the local addresses a process has TCP listeners and
// unconnected UDP sockets on.
func listeners(t *testing.T, pid int) []string {
	t.Helper()
	proc := "/proc/" + strconv.Itoa(pid)
	inodes := map[string]bool{}
	fds, err := filepath.Glob(proc + "/fd/*")
	if err != nil {
		t.Fatal(err)
	}
	for _, fd := range fds {
		if target, err := os.Readlink(fd); err == nil && strings.HasPrefix(target, "socket:[") {
			inodes[strings.TrimSuffix(strings.TrimPrefix(target, "socket:["), "]")] = true
		}
	}
	var out []string
	for _, table := range []string{"tcp", "tcp6", "udp", "udp6"} {
		f, err := os.Open(proc + "/net/" + table)
		if err != nil {
			continue
		}
		lines := bufio.NewScanner(f)
		for lines.Scan() {
			fields := strings.Fields(lines.Text())
			if len(fields) < 10 || !inodes[fields[9]] {
				continue
			}
			if strings.HasPrefix(table, "tcp") && fields[3] != "0A" { // listening
				continue
			}
			if strings.HasPrefix(table, "udp") && !strings.HasSuffix(fields[2], ":0000") {
				continue
			}
			out = append(out, table+" "+procAddr(fields[1]))
		}
		_ = f.Close()
	}
	return out
}

// procAddr decodes /proc/net's hexadecimal address.
func procAddr(s string) string {
	host, port, _ := strings.Cut(s, ":")
	var ip net.IP
	for i := 0; i+8 <= len(host); i += 8 {
		word, _ := strconv.ParseUint(host[i:i+8], 16, 32)
		ip = binary.NativeEndian.AppendUint32(ip, uint32(word))
	}
	return ip.String() + ":" + port
}

func TestSupervisorEndToEnd(t *testing.T) {
	if !isolatedNetwork() {
		t.Skip("starts services: run in an isolated network namespace (unshare -n)")
	}
	pkg := t.TempDir()
	goBuild(t, "../..", filepath.Join(pkg, "mmogbrain"))
	goBuild(t, "../../../dn-dedicated", filepath.Join(pkg, "dn-dedicated"), "GOWORK=off")
	writeFile(t, filepath.Join(pkg, "dn_host_loadout.dll"), "mod")
	gameData, err := filepath.Abs("../../../data")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(gameData, filepath.Join(pkg, "data")); err != nil {
		t.Fatal(err)
	}
	game := fakeGame(t, "#!/bin/sh\nexec sleep 600\n")
	data := t.TempDir()

	stdinR, stdinW := io.Pipe()
	stdoutR, stdoutW := io.Pipe()
	done := make(chan error, 1)
	go func() {
		err := run([]string{"run", "-data", data, "-package", pkg, "-game", game, "-name", "Ada"}, stdinR, json.NewEncoder(stdoutW))
		done <- err
		_ = stdoutW.Close()
	}()
	// Whatever happens, tell it to stop.
	defer func() { _ = stdinW.Close() }()
	events := json.NewDecoder(stdoutR)
	var ready event
	if err := events.Decode(&ready); err != nil || ready.Event != "ready" {
		t.Fatalf("no ready event: %+v %v %v", ready, err, <-done)
	}
	if ready.Username != "Ada" || ready.Token == "" || ready.Profile != "local" || ready.GatewayHost != "127.0.0.1" {
		t.Errorf("ready: %+v", ready)
	}

	// What the two services listen on.
	services := ownChildren(t)
	if len(services) != 2 {
		t.Fatalf("%d services running", len(services))
	}
	open := 0
	for _, pid := range services {
		for _, addr := range listeners(t, pid) {
			open++
			if !strings.Contains(addr, " 127.0.0.1:") {
				t.Errorf("listening beyond this machine: %s", addr)
			}
		}
	}
	if open < 4 { // HTTP, gateway, game socket, battle server control
		t.Errorf("only %d listeners seen", open)
	}

	// The sign-in works, and a new player has nothing to download yet.
	req, err := http.NewRequest("GET", ready.HTTP+"/launcher/save", nil)
	if err != nil {
		t.Fatal(err)
	}
	req.Header.Set("Authorization", "Bearer "+ready.Token)
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	_ = resp.Body.Close()
	if resp.StatusCode != http.StatusNotFound {
		t.Errorf("save of a new player: %d", resp.StatusCode)
	}

	// A second one on the same data is refused.
	// Its launcher stays: a closed stdin would read as "stop" and hide why.
	var second strings.Builder
	held, holding := io.Pipe()
	defer func() { _ = holding.Close() }()
	err = run([]string{"run", "-data", data, "-package", pkg, "-game", game}, held, json.NewEncoder(&second))
	if err == nil || !strings.Contains(err.Error(), "already running") {
		t.Errorf("second copy: %v %s", err, second.String())
	}

	if _, err := io.WriteString(stdinW, "stop\n"); err != nil {
		t.Fatal(err)
	}
	var stopped event
	if err := events.Decode(&stopped); err != nil || stopped.Event != "stopped" {
		t.Fatalf("after stop: %+v %v", stopped, err)
	}
	select {
	case err := <-done:
		if err != nil {
			t.Fatal(err)
		}
	case <-time.After(30 * time.Second):
		t.Fatal("did not stop")
	}
	if left := ownChildren(t); len(left) != 0 {
		t.Errorf("still running: %v", left)
	}
}
