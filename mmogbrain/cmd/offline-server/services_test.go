package main

import (
	"net"
	"slices"
	"strings"
	"testing"
)

// isolatedNetwork reports whether this process sees only the loopback
// interface, as under `unshare -n`. Tests that start services or take their
// ports need it: a machine running the tests may also be running the server.
func isolatedNetwork() bool {
	interfaces, err := net.Interfaces()
	if err != nil {
		return false
	}
	for _, i := range interfaces {
		if i.Flags&net.FlagLoopback == 0 {
			return false
		}
	}
	return true
}

// Every address the services are given is this machine's loopback.
// (end_to_end_linux_test.go looks at the sockets they open.)
func TestServicesGetLoopbackAddressesOnly(t *testing.T) {
	p := ports{http: 1001, gateway: 1002, firmament: 1003, control: 1004, battle: 1005}
	settings := append(mmogbrainEnv(p, certPaths("c"), "db", "data", "j", "a", "i"), dedicatedEnv(p, "i")...)
	args := dedicatedArgs(p, "exe", "logs")
	for i, a := range args {
		if a == "--addr" || a == "--server-ip" {
			settings = append(settings, a+"="+args[i+1])
		}
	}
	checked := 0
	for _, kv := range settings {
		name, value, _ := strings.Cut(kv, "=")
		switch {
		case name == "SERVER_IP" || name == "DN_BIND_IP" || name == "--server-ip":
		case strings.HasSuffix(name, "ADDR") || name == "--addr" || name == "DN_MMOG_HTTP" || strings.HasSuffix(name, "_URL"):
			host, _, err := net.SplitHostPort(strings.TrimPrefix(value, "http://"))
			if err != nil {
				t.Fatalf("%s: %v", kv, err)
			}
			value = host
		default:
			continue
		}
		checked++
		if value != "127.0.0.1" {
			t.Errorf("%s is not loopback", kv)
		}
	}
	// ADDR, GATEWAY_ADDR, FIRMAMENT_ADDR, GAME_MGR_URL, AUTH_URL, SERVER_IP,
	// DN_BIND_IP, DN_MMOG_HTTP, --addr, --server-ip.
	if checked != 10 {
		t.Errorf("checked %d addresses", checked)
	}
}

func TestPlayersEnvironmentDoesNotReachTheServices(t *testing.T) {
	got := cleanEnv([]string{"PATH=x", "WINEPREFIX=y", "SystemRoot=z", "DN_SKIP_ONBOARDING=1", "PUBLIC_HOST=example.org",
		"JWT_SECRET=leak", "Server_IP=10.0.0.1", "GAME_BINARY=other", "ADDR=:80", "ADMIN_KEY=k", "Data_Dir=d"})
	if want := []string{"PATH=x", "WINEPREFIX=y", "SystemRoot=z"}; !slices.Equal(got, want) {
		t.Errorf("kept %v", got)
	}
}

func TestPortsAreDistinct(t *testing.T) {
	if !isolatedNetwork() {
		t.Skip("takes ports: run in an isolated network namespace (unshare -n)")
	}
	held, err := net.ListenPacket("udp", "127.0.0.1:7777")
	if err != nil {
		t.Fatal(err)
	}
	defer held.Close()
	p, err := pickPorts()
	if err != nil {
		t.Fatal(err)
	}
	if p.http != 8083 || p.gateway != 65443 || p.firmament != 48843 || p.control != 8085 {
		t.Errorf("free usual ports were not used: %+v", p)
	}
	if p.battle != 7777+battlePorts {
		t.Errorf("battle port %d over a taken one", p.battle)
	}
}
