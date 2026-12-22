package main

import "testing"

func TestMachineLocalPath(t *testing.T) {
	t.Setenv("DN_GATEWAY_ADMIN", "")
	for p, want := range map[string]bool{
		"/battle/result":         true,
		"/battle/tune":           true,
		"/battle":                true,
		"/online":                true,
		"/x/../battle/result":    true,
		"//battle/loadout":       true,
		"/admin":                 true,
		"/admin/dashboard":       true,
		"/admin/api/login":       true,
		"/x/../admin/api/audit":  true,
		"/administrator":         false,
		"/battleship":            false,
		"/auth/":                 false,
		"/dn/ca.crt":             false,
		"/v2/dreadnought/online": false,
	} {
		if got := machineLocalPath(p); got != want {
			t.Errorf("%s: %v, want %v", p, got, want)
		}
	}
	t.Setenv("DN_GATEWAY_ADMIN", "1")
	if machineLocalPath("/admin/dashboard") || !machineLocalPath("/battle/result") {
		t.Error("DN_GATEWAY_ADMIN=1 opens /admin and nothing else")
	}
}
