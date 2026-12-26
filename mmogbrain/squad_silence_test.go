package main

import (
	"testing"
	"time"
)

// A close that never reaches the server leaves a connection that sends nothing:
// the member goes after maxSquadSilence, not after the 15 minutes that close it.
func TestSilentConnectionLeavesTheSquad(t *testing.T) {
	useSquadTestServer(t)
	tick, silence := mmogReadTick, maxSquadSilence
	mmogReadTick, maxSquadSilence = 20*time.Millisecond, 500*time.Millisecond
	t.Cleanup(func() { mmogReadTick, maxSquadSilence = tick, silence })

	a := loginTestGameClient(t, squadTestA)
	b := loginTestGameClient(t, squadTestB)
	formSquadOf(t, squadTestA, squadTestB)

	// b goes on pinging, a says nothing more.
	for end := time.Now().Add(10 * time.Second); b.got("YA_SquadLeave") == nil && time.Now().Before(end); {
		b.ping()
		time.Sleep(50 * time.Millisecond)
	}
	if squadHubInstance.squadIDOf(squadTestA) != "" || b.got("YA_SquadLeave") == nil {
		t.Fatal("the silent player is still in the squad")
	}
	// The connection is still open, and a client that was only stalled is told.
	time.Sleep(100 * time.Millisecond)
	if p := a.got("YA_SquadLeave"); p == nil || !squadField(p, "pid", squadTestA) {
		t.Errorf("the silent player was not told: %q", p)
	}
	if !squadHubInstance.isOnline(squadTestA) {
		t.Error("the quiet connection was dropped")
	}
}
