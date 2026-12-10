package main

import "testing"

// A slot in a match whose result the player already has is no longer
// "matched": the squad leader re-queued while a slow member's client was still
// loading the hangar, and the member was sent YA_Connect to the finished
// match's port -- which the next match then reused (2026-12-09 19:09).
func TestFinishedMatchSlotIsNotMatched(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "11111111111111111111111111111111"
	insertMatch := func(id, mode, battleID string, port int) {
		t.Helper()
		if _, err := database.Exec(
			`INSERT INTO matches(id,game_mode,map,server_ip,server_port,status,created_at,started_at,battle_match_id)
			 VALUES(?,?,?,?,?,'active',strftime('%Y-%m-%dT%H:%M:%SZ','now'),strftime('%Y-%m-%dT%H:%M:%SZ','now'),?)`,
			id, mode, "Gorge", "10.0.0.73", port, battleID); err != nil {
			t.Fatalf("insert match: %v", err)
		}
		if _, err := database.Exec(`INSERT INTO match_slots(match_id,user_id,team) VALUES(?,?,1)`, id, pid); err != nil {
			t.Fatalf("insert slot: %v", err)
		}
	}
	result := func(battleID string) {
		t.Helper()
		if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id,team,outcome) VALUES(?,?,1,'win')`,
			battleID, pid); err != nil {
			t.Fatalf("insert result: %v", err)
		}
	}

	// Playing: the slot counts.
	insertMatch("m-old", "TDM", "b-old", 7903)
	if got := currentMmogMatchmakingStatus(pid); got.state != "matched" || got.serverPort != 7903 {
		t.Fatalf("player in a running match: %q port %d, want matched 7903", got.state, got.serverPort)
	}
	// The result is in: the leftover slot no longer counts, and a squad queue
	// entry made meanwhile is what the player is.
	result("b-old")
	if _, err := database.Exec(
		`INSERT INTO queue_entries(id,user_id,game_mode,tier_min,tier_max,fleet_type,status,party_id) VALUES('q1',?,'TDM',1,5,3,'waiting','squad1')`,
		pid); err != nil {
		t.Fatal(err)
	}
	if got := currentMmogMatchmakingStatus(pid); got.state != "waiting" {
		t.Fatalf("player whose match is over: %q, want waiting (not matched to port %d)", got.state, got.serverPort)
	}
	// The next real match for them counts again.
	insertMatch("m-new", "TDM", "b-new", 7904)
	if got := currentMmogMatchmakingStatus(pid); got.state != "matched" || got.serverPort != 7904 {
		t.Fatalf("player in the next match: %q port %d, want matched 7904", got.state, got.serverPort)
	}
}

// Team Elimination posts a result per round while the match goes on (ids
// "<id>-r<n>"), so there a result does not end the slot.
func TestTeamEliminationRoundResultKeepsTheSlot(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "22222222222222222222222222222222"
	if _, err := database.Exec(
		`INSERT INTO matches(id,game_mode,map,server_ip,server_port,status,created_at,started_at,battle_match_id)
		 VALUES('te1','TE','Highlands','10.0.0.73',7905,'active',strftime('%Y-%m-%dT%H:%M:%SZ','now'),strftime('%Y-%m-%dT%H:%M:%SZ','now'),'b-te')`); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`INSERT INTO match_slots(match_id,user_id,team) VALUES('te1',?,1)`, pid); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id,team,outcome) VALUES('b-te',?,1,'win')`, pid); err != nil {
		t.Fatal(err)
	}
	if got := currentMmogMatchmakingStatus(pid); got.state != "matched" {
		t.Fatalf("TE player after round 1: %q, want still matched", got.state)
	}
}
