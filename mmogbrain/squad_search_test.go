package main

import (
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/google/uuid"
)

func testSlot(t *testing.T, matchID, pid, joined string) {
	t.Helper()
	db := currentMmogPlayerStateDB()
	if _, err := db.Exec(`INSERT OR IGNORE INTO matches(id,game_mode,map,status) VALUES(?,'TDM','m','active')`, matchID); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(`INSERT INTO match_slots(match_id,user_id,team,joined_at) VALUES(?,?,1,datetime('now',?))`, matchID, pid, joined); err != nil {
		t.Fatal(err)
	}
}

func testCount(t *testing.T, query string, args ...any) (n int) {
	t.Helper()
	if err := currentMmogPlayerStateDB().QueryRow(query, args...).Scan(&n); err != nil {
		t.Fatal(err)
	}
	return
}

func sendLeaveMatchmaking(pid string) {
	buildMmogRequestResponseFrame(uuid.New(), 800, "YA_LeaveMatchmaking", pid, nil)
}

func squadStates(pushes [][]byte) (states string) {
	for _, p := range pushes {
		if rtOf(p) == "YA_SquadInfo" {
			states += protocol.FirstStringField(p, "State")
		}
	}
	return
}

func searchingTestSquad(t *testing.T) (*squadHub, string, string) {
	t.Helper()
	useTempMmogPlayerStateDB(t)
	h, a, b := formTestSquad(t)
	if r := h.enterSquadMatchmaking(a, protocol.AppendStringField(nil, "GameType", "TDM")); !squadField(r, "result", "ok") {
		t.Fatalf("queue: %q", r)
	}
	h.drainPushes(a)
	h.drainPushes(b)
	h.takeArm(a)
	h.takeArm(b)
	return h, a, b
}

// A member's routine YA_LeaveMatchmaking for the last match, arriving after the
// leader queued again, is not a cancel.
func TestPostMatchLeaveKeepsTheSquadSearch(t *testing.T) {
	h, a, b := searchingTestSquad(t)
	testSlot(t, "old", b, "-12 minutes")
	if len(h.postMatchSlots(b)) != 1 {
		t.Fatal("the finished match's slot was not recognised (the connection would disarm)")
	}
	sendLeaveMatchmaking(b)
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries WHERE party_id=?`, h.squadIDOf(a)); n != 2 {
		t.Fatalf("%d queue entries after the routine leave, want both", n)
	}
	if n := testCount(t, `SELECT COUNT(*) FROM match_slots WHERE user_id=?`, b); n != 0 {
		t.Error("the finished match's slot was kept")
	}
	if got := squadStates(h.drainPushes(b)); got != "01" {
		t.Errorf("the member's squad states %q, want 0 then 1 (searching shown again)", got)
	}
	if got := len(h.drainPushes(a)); got != 0 {
		t.Errorf("the leader got %d pushes, want none", got)
	}
}

// The same message after the new match formed leaves the new slot alone.
func TestPostMatchLeaveKeepsTheNewMatch(t *testing.T) {
	h, a, b := searchingTestSquad(t)
	testSlot(t, "old", b, "-12 minutes")
	testSlot(t, "new", a, "+1 second")
	testSlot(t, "new", b, "+1 second")
	_, _ = currentMmogPlayerStateDB().Exec(`DELETE FROM queue_entries`)
	h.matchFound(a)
	sendLeaveMatchmaking(b)
	if n := testCount(t, `SELECT COUNT(*) FROM match_slots WHERE match_id='new'`); n != 2 {
		t.Errorf("%d players left in the new match, want 2", n)
	}
	if n := testCount(t, `SELECT COUNT(*) FROM match_slots WHERE match_id='old'`); n != 0 {
		t.Error("the finished match's slot was kept")
	}
}

// A real cancel after the match formed frees the whole squad's slots, so no
// member is sent into that match on the next search. Both a fresh match and a
// backfilled one (the slot is new, the match is not).
func TestSquadCancelAfterMatchFormedFreesSlots(t *testing.T) {
	_, a, b := searchingTestSquad(t)
	testSlot(t, "running", "cccccccccccccccccccccccccccccccc", "-2 minutes")
	testSlot(t, "running", a, "+1 second")
	testSlot(t, "running", b, "+1 second")
	_, _ = currentMmogPlayerStateDB().Exec(`DELETE FROM queue_entries`)
	sendLeaveMatchmaking(a)
	if n := testCount(t, `SELECT COUNT(*) FROM match_slots WHERE user_id IN (?,?)`, a, b); n != 0 {
		t.Errorf("%d squad slots left after the cancel", n)
	}
	if n := testCount(t, `SELECT COUNT(*) FROM match_slots`); n != 1 {
		t.Errorf("%d slots, want the other player's to stay", n)
	}
}

// Accepting an invite while the squad searches stops the search: the newcomer
// would not be in the match.
func TestAcceptWhileSearchingStopsTheSearch(t *testing.T) {
	h, a, b := searchingTestSquad(t)
	const c = "cccccccccccccccccccccccccccccccc"
	h.connected(c)
	h.invite(a, c)
	h.drainPushes(a)
	h.accept(c, a)
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries`); n != 0 {
		t.Fatalf("%d queue entries left", n)
	}
	for _, p := range []string{a, b} {
		pushes := h.drainPushes(p)
		if len(pushes) != 2 || rtOf(pushes[0]) != "YA_LeftQueue" || squadStates(pushes) != "0" {
			t.Errorf("%s pushes %v, want YA_LeftQueue then State 0", p[:4], pushes)
		}
	}
	if r := h.enterSquadMatchmaking(a, protocol.AppendStringField(nil, "GameType", "TDM")); !squadField(r, "result", "ok") {
		t.Fatalf("re-queue: %q", r)
	}
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries`); n != 3 {
		t.Errorf("%d queued, want 3", n)
	}
}

// Closing the queue ends a squad's search, so it can queue again once open,
// and a squad cannot queue while it is closed.
func TestQueueCloseAndSquads(t *testing.T) {
	h, a, _ := searchingTestSquad(t)
	t.Cleanup(openQueue)
	closeQueue("")
	req := protocol.AppendStringField(nil, "GameType", "TDM")
	if r := h.enterSquadMatchmaking(a, req); !squadField(r, "result", "queue_closed") {
		t.Fatalf("queueing while closed: %q", r)
	}
	openQueue()
	if r := h.enterSquadMatchmaking(a, req); !squadField(r, "result", "ok") {
		t.Fatalf("after opening: %q", r)
	}
}
