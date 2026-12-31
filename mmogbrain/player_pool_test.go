package main

import (
	"fmt"
	"strings"
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/matchmaker"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

func poolTestPID(i int) string { return strings.Repeat(fmt.Sprintf("%x", 10+i), 32) }

// poolTest puts n players online, all in pool "friday", the first as lead.
func poolTest(t *testing.T, n int) (h *poolHub, pids []string, told map[string][]string) {
	t.Helper()
	useTempMmogPlayerStateDB(t)
	oldSquads, oldPools, oldTell := squadHubInstance, poolHubInstance, poolTell
	squadHubInstance, poolHubInstance = newSquadHub(), newPoolHub()
	told = map[string][]string{}
	poolTell = func(pid, text string) { told[pid] = append(told[pid], text) }
	t.Cleanup(func() { squadHubInstance, poolHubInstance, poolTell = oldSquads, oldPools, oldTell })
	for i := 0; i < n; i++ {
		pid := poolTestPID(i)
		pids = append(pids, pid)
		squadHubInstance.connected(pid)
		if r := poolHubInstance.command(pid, "Friday"); !strings.Contains(r, "friday") {
			t.Fatalf("join: %q", r)
		}
	}
	return poolHubInstance, pids, told
}

func pressPlay(pid string) []byte {
	return buildMmogEnterMatchmakingPayload("YA_EnterMatchmaking", pid, protocol.AppendStringField(nil, "GameType", "TDM"))
}

func poolQueued(t *testing.T, party string) int {
	return testCount(t, `SELECT COUNT(*) FROM queue_entries WHERE party_id=? AND status='waiting'`, party)
}

// The lead presses Play: everybody is queued as one pool, and the others'
// connections watch for the match. Another member's Play queues nobody.
func TestPoolLeadQueuesEverybody(t *testing.T) {
	_, p, told := poolTest(t, 4)
	pressPlay(p[1])
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries`); n != 1 || queuedParty(t, p[1]) != "" {
		t.Fatalf("a member's own Play queued %d players", n)
	}
	pressPlay(p[0])
	party := queuedParty(t, p[0])
	if !strings.HasPrefix(party, matchmaker.PoolPartyPrefix) || poolQueued(t, party) != 4 {
		t.Fatalf("party %q with %d queued, want all 4", party, poolQueued(t, party))
	}
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries`); n != 4 {
		t.Errorf("%d entries, want 4 (one each)", n)
	}
	for _, m := range p[1:] {
		if squadHubInstance.takeArm(m) != 1 {
			t.Errorf("%s: connection not told to watch for the match", m[:4])
		}
		if l := told[m]; len(l) == 0 || !strings.Contains(l[len(l)-1], "Team Deathmatch") {
			t.Errorf("%s was told %q", m[:4], l)
		}
	}
	// Pressing Play as well keeps a member in the pool's search.
	pressPlay(p[2])
	if queuedParty(t, p[2]) != party {
		t.Error("a member who pressed Play too fell out of the pool's search")
	}
}

func TestPoolLeadCancelStopsEverybody(t *testing.T) {
	_, p, _ := poolTest(t, 3)
	pressPlay(p[0])
	party := queuedParty(t, p[0])
	sendLeaveMatchmaking(p[2]) // a member steps out alone
	if poolQueued(t, party) != 2 {
		t.Fatalf("%d queued after one member left, want 2", poolQueued(t, party))
	}
	squadHubInstance.takeArm(p[1])
	sendLeaveMatchmaking(p[0])
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries`); n != 0 {
		t.Errorf("%d still queued after the lead cancelled", n)
	}
	if squadHubInstance.takeArm(p[1]) != -1 {
		t.Error("a member's connection still watches for the match")
	}
}

// Who cannot play is left out and named; the rest queue.
func TestPoolLeavesOutWhoCannotPlay(t *testing.T) {
	_, p, told := poolTest(t, 4)
	testSlot(t, "running", p[2], "-1 minutes")
	if _, err := currentMmogPlayerStateDB().Exec(`UPDATE matches SET created_at=datetime('now')`); err != nil {
		t.Fatal(err)
	}
	customRooms.Lock()
	customRooms.byPlayer[p[3]] = &customRoom{}
	customRooms.Unlock()
	t.Cleanup(func() { customRooms.Lock(); delete(customRooms.byPlayer, p[3]); customRooms.Unlock() })
	pressPlay(p[0])
	if n := poolQueued(t, queuedParty(t, p[0])); n != 2 {
		t.Fatalf("%d queued, want the lead and one member", n)
	}
	last := told[p[0]][len(told[p[0]])-1]
	if !strings.Contains(last, "still in a match") || !strings.Contains(last, "in a custom game") {
		t.Errorf("the lead was told %q", last)
	}
	if testCount(t, `SELECT COUNT(*) FROM match_slots WHERE user_id=?`, p[2]) != 1 {
		t.Error("the slot of a match still being played was taken away")
	}
}

// A slow member: their last match is over, but their client has not left it
// yet when the lead queues again. They are in the new search, and the late
// leave does not take them out.
func TestPoolKeepsASlowMember(t *testing.T) {
	for _, c := range []struct {
		mode    string
		results []string
		in      bool
	}{
		{"TDM", []string{"loss"}, true},
		{"TE", []string{"loss"}, false}, // round 2 is being played
		{"TE", []string{"loss", "win", "loss"}, true},
		{"TE", []string{"win", "win"}, true},
	} {
		t.Run(fmt.Sprint(c.mode, c.results), func(t *testing.T) {
			h, p, _ := poolTest(t, 3)
			db := currentMmogPlayerStateDB()
			testSlot(t, "old", p[1], "-10 minutes")
			if _, err := db.Exec(`UPDATE matches SET game_mode=?, battle_match_id='b1', created_at=datetime('now','-10 minutes')`, c.mode); err != nil {
				t.Fatal(err)
			}
			for i, r := range c.results {
				id := "b1"
				if i > 0 {
					id = fmt.Sprintf("b1-r%d", i+1)
				}
				if _, err := db.Exec(`INSERT INTO battle_results(match_id,user_id,outcome) VALUES(?,?,?)`, id, p[1], r); err != nil {
					t.Fatal(err)
				}
			}
			pressPlay(p[0])
			if in := queuedParty(t, p[1]) != ""; in != c.in {
				t.Fatalf("queued %v, want %v", in, c.in)
			}
			if !c.in {
				return
			}
			if s := currentMmogMatchmakingStatus(p[1]); s.state != "waiting" {
				t.Errorf("state %q, want waiting: the old match would pull them back", s.state)
			}
			if !h.routineLeaveDue(p[1]) {
				t.Fatal("the late leave is not expected")
			}
			squadHubInstance.drainPushes(p[1])
			sendLeaveMatchmaking(p[1])
			if queuedParty(t, p[1]) == "" {
				t.Error("the late leave of the old match took them out of the search")
			}
			if s := squadStates(squadHubInstance.drainPushes(p[1])); s != "01" {
				t.Errorf("after the late leave they were sent states %q, want the search again", s)
			}
			sendLeaveMatchmaking(p[1]) // a real cancel
			if queuedParty(t, p[1]) != "" {
				t.Error("a second leave did not take them out")
			}
			if s := squadStates(squadHubInstance.drainPushes(p[1])); s != "" {
				t.Errorf("after cancelling they were sent states %q", s)
			}
		})
	}
}

// The members' clients show the search: a squad record with no squad in it (the
// client compares its ID with its own), idle first since it acts on a change.
func TestPoolMembersSeeTheSearch(t *testing.T) {
	_, p, told := poolTest(t, 3)
	for _, m := range p {
		squadHubInstance.drainPushes(m)
	}
	pressPlay(p[0])
	fleet := testCount(t, `SELECT fleet_type FROM queue_entries WHERE user_id=?`, p[0])
	for _, m := range p[1:] {
		pushes := squadHubInstance.drainPushes(m)
		if s := squadStates(pushes); s != "01" {
			t.Fatalf("member was sent states %q, want idle then searching", s)
		}
		last := pushes[len(pushes)-1]
		for field, want := range map[string]string{"ID": strings.Repeat("0", 32), "PIDLeader": strings.Repeat("0", 32),
			"GameMode": "TDM", "FleetType": fmt.Sprint(fleet), "CancellingPlayerName": "", "PID": ""} {
			if got := protocol.FirstStringField(last, field); got != want {
				t.Errorf("%s = %q, want %q", field, got, want)
			}
		}
	}
	if s := squadStates(squadHubInstance.drainPushes(p[0])); s != "" {
		t.Errorf("the lead, who pressed Play, was sent states %q", s)
	}

	// A member's Cancel is their own; the lead hears of it.
	sendLeaveMatchmaking(p[1])
	if l := told[p[0]]; !strings.Contains(l[len(l)-1], "stepped out") {
		t.Errorf("the lead was told %q", l)
	}
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries`); n != 2 {
		t.Errorf("%d queued after one member cancelled, want 2", n)
	}
	// The lead's Cancel ends it for the others.
	squadHubInstance.drainPushes(p[2])
	sendLeaveMatchmaking(p[0])
	left := false
	for _, m := range squadHubInstance.drainPushes(p[2]) {
		left = left || rtOf(m) == "YA_LeftQueue"
	}
	if !left {
		t.Error("the member's client still shows the search after the lead cancelled")
	}
}

// Closing the game leaves the pool; the next in line leads.
func TestPoolLeadGoes(t *testing.T) {
	h, p, told := poolTest(t, 3)
	pressPlay(p[0])
	squadHubInstance.disconnected(p[0])
	if n := testCount(t, `SELECT COUNT(*) FROM queue_entries`); n != 0 {
		t.Errorf("%d still queued without their lead", n)
	}
	if !h.leads(p[1]) {
		t.Fatal("the second player did not become the lead")
	}
	if l := told[p[1]]; !strings.Contains(l[len(l)-1], "You are the lead now") {
		t.Errorf("the new lead was told %q", l)
	}
	h.command(p[1], "leave")
	h.command(p[2], "leave")
	if len(h.byName) != 0 || len(h.byPlayer) != 0 {
		t.Error("an empty pool was kept")
	}
}

func TestPoolCommandRefusals(t *testing.T) {
	h, p, _ := poolTest(t, poolMaxMembers-10)
	for _, bad := range []string{"a", "two words", "naam!", strings.Repeat("x", 21)} {
		if r := h.command(p[0], bad); !strings.Contains(r, "2 to 20") {
			t.Errorf("%q answered %q", bad, r)
		}
	}
	if name, _ := h.membersOf(p[0]); name != "friday" {
		t.Error("a bad name took the player out of their pool")
	}
	if r := h.command(p[0], ""); !strings.Contains(r, "6 of 16") {
		t.Errorf("status %q", r)
	}
	// Joining a squad ends the pool membership, and a squad member cannot join.
	squadHubInstance.invite(p[0], p[1])
	if !h.leads(p[0]) {
		t.Error("an invite alone took the lead out of the pool")
	}
	squadHubInstance.accept(p[1], p[0])
	if name, _ := h.membersOf(p[1]); name != "" {
		t.Error("still in the pool while in a squad")
	}
	if r := h.command(p[1], "friday"); !strings.Contains(r, "Leave your squad first") {
		t.Errorf("a squad member was answered %q", r)
	}
	if !h.leads(p[2]) {
		t.Error("the third player did not become the lead")
	}
}

// A member whose game went silent is not queued with the pool any more.
func TestPoolDropsASilentMember(t *testing.T) {
	h, p, _ := poolTest(t, 3)
	squadHubInstance.leaveSilent(p[1], squadHubInstance.connected(p[1])-1) // an older connection
	h.command(p[1], "friday")
	squadHubInstance.leaveSilent(p[1], squadHubInstance.current[p[1]])
	if name, _ := h.membersOf(p[1]); name != "" {
		t.Error("still in the pool")
	}
	if _, members := h.membersOf(p[0]); len(members) != 2 {
		t.Errorf("%d left in the pool, want 2", len(members))
	}
}
