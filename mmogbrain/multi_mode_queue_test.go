package main

import (
	"bytes"
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// The client's request with two modes ticked, as captured 2026-12-13
// (fleet id made up): "GameTypes" with the modes in one string.
func multiModeEnterMatchmakingRequest(modes string) []byte {
	var b []byte
	b = protocol.AppendStringField(b, "RT", "YA_EnterMatchmaking")
	b = protocol.AppendStringField(b, "Name", "*matchmaking")
	b = protocol.AppendStringField(b, "Version", "1.0001.4.13.1-1001076689+main")
	b = protocol.AppendStringField(b, "MapName", "ANY")
	b = protocol.AppendStringField(b, "GameTypes", modes)
	b = protocol.AppendStringField(b, "FleetID", "96df9f85c31747f8946682ff21b1eaf8")
	b = protocol.AppendStringField(b, "Cluster", "")
	b = protocol.AppendInt32Field(b, "MaintenanceCost", 42)
	return b
}

func TestSeveralModesEnterTheQueue(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	queuedMode := func(pid string) string {
		var mode string
		if err := database.QueryRow(`SELECT game_mode FROM queue_entries WHERE user_id=?`, pid).Scan(&mode); err != nil {
			t.Fatalf("%s not queued: %v", pid, err)
		}
		return mode
	}

	// Nobody waiting: TDM when it is one of them.
	const a = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	resp := buildMmogEnterMatchmakingPayload("YA_EnterMatchmaking", a, multiModeEnterMatchmakingRequest("Onslaught TDM"))
	if bytes.Contains(resp, []byte("unsupported game mode")) {
		t.Fatal(`"Onslaught TDM" was refused as an unsupported mode (the operator's "invalid game type")`)
	}
	if m := queuedMode(a); m != "TDM" {
		t.Errorf(`"Onslaught TDM", nobody waiting: queued %s, want TDM`, m)
	}

	// Someone waits in Onslaught: the next such player joins them.
	const b = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
	if _, err := database.Exec(`INSERT INTO queue_entries(id,user_id,game_mode) VALUES('w1','cccccccccccccccccccccccccccccccc','Onslaught'),('w2','dddddddddddddddddddddddddddddddd','Onslaught')`); err != nil {
		t.Fatal(err)
	}
	buildMmogEnterMatchmakingPayload("YA_EnterMatchmaking", b, multiModeEnterMatchmakingRequest("Onslaught TDM TER TurboTDM"))
	if m := queuedMode(b); m != "Onslaught" {
		t.Errorf("2 waiting in Onslaught, 1 in TDM: queued %s, want Onslaught", m)
	}
}

func TestMultiModeQueueChoice(t *testing.T) {
	for raw, want := range map[string]string{
		"Onslaught TDM TE TER PodTDM HAVOC BC TurboTDM": "TDM",
		"TER TurboTDM": "TER",
		"HAVOC BC":     "Havoc",
		"Nonsense ANY": "",
	} {
		if got, _ := multiModeQueueChoice(nil, raw); got != want {
			t.Errorf("%q: %q, want %q", raw, got, want)
		}
	}
}
