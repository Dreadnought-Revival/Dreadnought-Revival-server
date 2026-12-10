package main

import (
	"net/http/httptest"
	"strings"
	"testing"
)

// /battle/player's member= line: 1 for a player the server put into the
// host's match -- also after their slot was deleted by a queue leave (a
// reconnect) -- 0 for anyone else (a stale YA_Connect into a reused port),
// and no line at all for a host whose match the server does not know.
func TestBattlePlayerMemberLine(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const member = "33333333333333333333333333333333"
	const stranger = "44444444444444444444444444444444"
	if _, err := database.Exec(
		`INSERT INTO matches(id,game_mode,map,server_ip,server_port,status,created_at,started_at,battle_match_id)
		 VALUES('m1','TurboTDM','Space','10.0.0.73',7903,'active',datetime('now'),datetime('now'),'host-match-1')`); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`INSERT INTO match_slots(match_id,user_id,team) VALUES('m1',?,1)`, member); err != nil {
		t.Fatal(err)
	}
	ask := func(pid, match string) string {
		t.Helper()
		req := httptest.NewRequest("GET", "/battle/player?pid="+pid+"&match="+match, nil)
		req.RemoteAddr = "127.0.0.1:5000"
		rec := httptest.NewRecorder()
		battlePlayerHandler(rec, req)
		if rec.Code != 200 {
			t.Fatalf("HTTP %d", rec.Code)
		}
		for _, line := range strings.Split(rec.Body.String(), "\n") {
			if strings.HasPrefix(line, "member=") {
				return line
			}
		}
		return ""
	}
	if got := ask(member, "host-match-1"); got != "member=1" {
		t.Errorf("player with a slot: %q, want member=1", got)
	}
	if got := ask(stranger, "host-match-1"); got != "member=0" {
		t.Errorf("player the match was never given: %q, want member=0", got)
	}
	// The player's own queue leave deletes the slot; a reconnect still belongs.
	if _, err := database.Exec(`DELETE FROM match_slots WHERE user_id=?`, member); err != nil {
		t.Fatal(err)
	}
	if got := ask(member, "host-match-1"); got != "member=1" {
		t.Errorf("player whose slot a queue leave deleted: %q, want member=1", got)
	}
	if got := ask(stranger, "not-a-match-we-made"); got != "" {
		t.Errorf("unknown host match: %q, want no member line", got)
	}
	if got := ask(member, ""); got != "" {
		t.Errorf("no match given: %q, want no member line", got)
	}
}
