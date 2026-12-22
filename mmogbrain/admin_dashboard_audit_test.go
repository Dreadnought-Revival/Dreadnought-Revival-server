package main

import (
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/matchmaker"
	"github.com/sirupsen/logrus"
)

// The faults the dashboard audit of 2026-12-22 found.

const auditTestPID = "a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1"

// A change to an account by an admin is not a sign of the player; a login is.
func TestLastSeenIsThePlayersOwn(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	if err := seedMmogPlayerState(database, auditTestPID); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`UPDATE player_state SET last_seen='2026-01-02 03:04:05'`); err != nil {
		t.Fatal(err)
	}
	seen := func() (s string) {
		if err := database.QueryRow(`SELECT last_seen FROM player_state WHERE user_id=?`, auditTestPID).Scan(&s); err != nil {
			t.Fatal(err)
		}
		return s
	}
	req := httptest.NewRequest(http.MethodPost, "/admin/api/players/"+auditTestPID+"/currency", strings.NewReader(`{"mode":"add","credits":5}`))
	req.Header.Set("X-Admin-Key", "test-admin-key")
	rec := httptest.NewRecorder()
	adminTestRouter().ServeHTTP(rec, req)
	if rec.Code != http.StatusOK || seen() != "2026-01-02 03:04:05" {
		t.Errorf("after a balance change (%d): last seen %s", rec.Code, seen())
	}
	buildMmogLoginSuccessPayload(auditTestPID)
	if s := seen(); s < time.Now().UTC().Add(-time.Minute).Format("2006-01-02 15:04:05") {
		t.Errorf("after a login: last seen %s", s)
	}
}

// Only the gateway on this machine is believed about who is calling, and only
// the address it added itself.
func TestRequestIP(t *testing.T) {
	for _, c := range []struct{ remote, fwd, want string }{
		{"127.0.0.1:5000", "", "127.0.0.1"},
		{"127.0.0.1:5000", "198.51.100.7", "198.51.100.7"},
		{"127.0.0.1:5000", "203.0.113.9, 198.51.100.7", "198.51.100.7"},
		{"127.0.0.1:5000", "nonsense", "127.0.0.1"},
		{"192.0.2.4:5000", "198.51.100.7", "192.0.2.4"},
	} {
		r := httptest.NewRequest(http.MethodGet, "/admin/api/overview", nil)
		r.RemoteAddr = c.remote
		if c.fwd != "" {
			r.Header.Set("X-Forwarded-For", c.fwd)
		}
		if got := requestIP(r); got != c.want {
			t.Errorf("from %s with %q: %s, want %s", c.remote, c.fwd, got, c.want)
		}
	}
}

// A queue an admin closed by hand survives a restart wait that is cancelled.
func TestRestartWaitKeepsAHandClosedQueue(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	savedMM := activeMatchmaker
	activeMatchmaker = matchmaker.New(database, logrus.New(), "http://127.0.0.1:1", "", 2)
	t.Cleanup(func() { openQueue(); activeMatchmaker = savedMM })
	var running atomic.Int32
	running.Store(1)
	fakeRestart(t, &running, nil)

	closeQueue("back at nine")
	if err := startRestartWait(httptest.NewRequest(http.MethodPost, "/", nil), true, ""); err != nil {
		t.Fatal(err)
	}
	if _, msg := queueClosedState(); msg != "back at nine" {
		t.Errorf("the wait replaced the message with %q", msg)
	}
	cancelRestartWait()
	if closed, msg := queueClosedState(); !closed || msg != "back at nine" {
		t.Errorf("after the cancel: closed %v, %q", closed, msg)
	}

	openQueue()
	if err := startRestartWait(httptest.NewRequest(http.MethodPost, "/", nil), true, ""); err != nil {
		t.Fatal(err)
	}
	if closed, _ := queueClosedState(); !closed {
		t.Error("the wait did not close the open queue")
	}
	cancelRestartWait()
	if closed, _ := queueClosedState(); closed {
		t.Error("the wait closed the queue and left it closed")
	}
}

// Matches that started in the same second all come up when paging; a later
// round's result finds its match.
func TestAdminMatchesPagingAndRounds(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	for _, q := range []string{
		`INSERT INTO matches(id,battle_match_id,game_mode,map,status,created_at) VALUES
			('m1','b1','TE','/Game/Maps/MP/Gorge/X','ended','2026-10-09T01:00:00Z'),
			('m2','b2','TE','/Game/Maps/MP/Gorge/X','ended','2026-10-09T01:00:00Z'),
			('m3','b3','TE','/Game/Maps/MP/Gorge/X','ended','2026-10-09T01:00:00Z')`,
		`INSERT INTO player_state(user_id,display_name) VALUES('` + auditTestPID + `','Pilot-07')`,
		`INSERT INTO battle_results(match_id,user_id,team,outcome) VALUES('b2-r2','` + auditTestPID + `',1,'win')`,
	} {
		if _, err := database.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	got, before := []string{}, ""
	for range 3 {
		_, out := liveGet(t, "/admin/api/matches?limit=1&before="+url.QueryEscape(before))
		for _, m := range out["matches"].([]any) {
			got = append(got, m.(map[string]any)["id"].(string))
		}
		before, _ = out["next_before"].(string)
	}
	if strings.Join(got, " ") != "m1 m2 m3" {
		t.Errorf("pages of one: %v, want m1 m2 m3", got)
	}
	for _, q := range []string{"pilot-07", auditTestPID[:8]} {
		_, out := liveGet(t, "/admin/api/matches?q="+q)
		ms := out["matches"].([]any)
		if len(ms) != 1 || ms[0].(map[string]any)["id"] != "m2" || ms[0].(map[string]any)["players"] != float64(1) {
			t.Errorf("q=%s: %v", q, ms)
		}
	}
}

func TestAdminTelemetryFindsPartOfAName(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	for _, q := range []string{
		`INSERT INTO player_state(user_id,display_name) VALUES('` + auditTestPID + `','Pilot-07')`,
		`INSERT INTO client_telemetry(user_id,rt,summary,fields,battle_id) VALUES('` + auditTestPID + `','X','','','')`,
	} {
		if _, err := database.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	for q, want := range map[string]int{"ilot": 1, "a1a1": 1, "nobody": 0} {
		if _, out := liveGet(t, "/admin/api/telemetry?q="+q); len(out["events"].([]any)) != want || len(out["types"].([]any)) != want {
			t.Errorf("q=%s: %v, want %d", q, out["events"], want)
		}
	}
}

// Match rooms say which match they are, and the total covers every channel.
func TestAdminChatRoomsNameTheirMatch(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	for _, q := range []string{
		`INSERT INTO matches(id,battle_match_id,game_mode,map,status,created_at) VALUES('m1','b1','TDM','/Game/Maps/MP/Gorge/X','ended','2026-10-09T01:00:00Z')`,
		`INSERT INTO chat_messages(id,channel,sender_id,content,sent_at) VALUES('1','m1.all','p','hi',datetime('now')),('2','dreadnought.global','p','hi',datetime('now'))`,
	} {
		if _, err := database.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	_, out := liveGet(t, "/admin/api/chat")
	if out["total_channels"] != float64(2) || out["total_messages"] != float64(2) {
		t.Errorf("totals: %v %v", out["total_channels"], out["total_messages"])
	}
	found := false
	for _, c := range out["channels"].([]any) {
		if c := c.(map[string]any); c["match"] == "m1" {
			found = c["mode"] == "TDM" && c["map"] == "Gorge" && c["started"] == "2026-10-09T01:00:00Z"
		}
	}
	if !found {
		t.Errorf("channels: %v", out["channels"])
	}
}
