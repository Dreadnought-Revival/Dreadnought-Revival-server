package matchmaker

import (
	"fmt"
	"testing"
	"time"
)

func queuePoolOf(t *testing.T, m *Matchmaker, prefix string, n int, at string) {
	t.Helper()
	for i := 0; i < n; i++ {
		u := fmt.Sprintf("%s%d", prefix, i)
		queueParty(t, m.DB, "q"+u, u, PoolPartyPrefix+prefix, at)
	}
}

// A pool of 8 plays one match, 4 a side, and who is with whom changes.
func TestPoolIsSpreadAtRandomOverBothTeams(t *testing.T) {
	withFirst := map[int]int{} // how often the first two were together
	for run := 0; run < 40; run++ {
		database := pvpTestDB(t)
		m, _ := pvpMatchmaker(t, database, 8)
		queuePoolOf(t, m, "p", 8, "2026-12-26T10:00:00Z")
		if err := m.formMatch("TDM", 1, 1); err != nil {
			t.Fatal(err)
		}
		teams := slotTeams(t, database)
		per := map[int]int{}
		for _, team := range teams {
			per[team]++
		}
		if len(teams) != 8 || per[1] != 4 || per[2] != 4 {
			t.Fatalf("teams %v, want 8 players, 4 a side", teams)
		}
		if teams["p0"] == teams["p1"] {
			withFirst[1]++
		} else {
			withFirst[0]++
		}
	}
	if withFirst[0] == 0 || withFirst[1] == 0 {
		t.Errorf("two players were always apart or always together in 40 matches: %v", withFirst)
	}
}

// With a squad of 3 in the match, the squad stays whole and the pool of 5
// makes the teams even.
func TestPoolEvensOutASquad(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 8)
	queuePoolOf(t, m, "p", 5, "2026-12-26T10:00:00Z")
	for _, u := range []string{"s1", "s2", "s3"} {
		queueParty(t, database, "q"+u, u, "squad", "2026-12-26T10:00:05Z")
	}
	if err := m.formMatch("TDM", 1, 1); err != nil {
		t.Fatal(err)
	}
	teams := slotTeams(t, database)
	per := map[int]int{}
	for _, team := range teams {
		per[team]++
	}
	if per[1] != 4 || per[2] != 4 {
		t.Errorf("teams %v, want 4 a side", teams)
	}
	if teams["s1"] != teams["s2"] || teams["s2"] != teams["s3"] {
		t.Errorf("squad split: %v", teams)
	}
}

// More players than fit, but only because a pool cannot be split: the older
// solo players start, and the pool keeps waiting whole.
func TestPoolThatDoesNotFitDoesNotBlockTheQueue(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 6)
	for i := 0; i < 4; i++ {
		queuePlayer(t, database, fmt.Sprintf("qs%d", i), fmt.Sprintf("solo%d", i), "TDM", "2026-12-26T09:00:00Z")
	}
	queuePoolOf(t, m, "p", 4, "2026-12-26T10:00:00Z")
	if err := m.formMatch("TDM", 1, 1); err != nil {
		t.Fatal(err)
	}
	if teams := slotTeams(t, database); len(teams) != 4 || teams["solo0"] == 0 {
		t.Fatalf("slots %v, want the 4 solo players", teams)
	}
	var waiting int
	_ = database.QueryRow(`SELECT COUNT(*) FROM queue_entries WHERE status='waiting'`).Scan(&waiting)
	if waiting != 4 {
		t.Errorf("%d waiting, want the whole pool", waiting)
	}
}

// Too few players and nobody skipped: the match still waits.
func TestShortQueueStillWaits(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 6)
	queuePoolOf(t, m, "p", 4, "2026-12-26T10:00:00Z")
	if err := m.formMatch("TDM", 1, 1); err != nil {
		t.Fatal(err)
	}
	if teams := slotTeams(t, database); len(teams) != 0 {
		t.Errorf("a match of 6 started with 4: %v", teams)
	}
}

// A running match is joined on one side, so a pool is never put into one.
func TestPoolIsNotBackfilled(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 16)
	m.BackfillWindow = 3 * time.Minute
	m.BackfillModes = map[string]bool{"TDM": true}
	addRunningMatch(t, m, "run", "TDM", 1, 30*time.Second, true, map[string]int{"a": 1, "b": 1, "c": 1})
	queuePoolOf(t, m, "p", 2, time.Now().UTC().Format(time.RFC3339))
	if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 0 {
		t.Errorf("placed %d (err %v), want 0", placed, err)
	}
}
