package matchmaker

import (
	"testing"
	"time"
)

// A late join must not tip the teams. 2026-12-11 19:43: a 1 v 1 match took a
// squad of 4 on team 1 and became 5 v 1 (players' report). Now the squad is
// not put into such a match; it gets one of its own.
func TestBackfillKeepsTeamsEven(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 16)
	m.BackfillWindow = 3 * time.Minute
	m.BackfillModes = map[string]bool{"TDM": true}
	addRunningMatch(t, m, "1v1", "TDM", 1, 30*time.Second, true, map[string]int{"solo1": 1, "solo2": 2})
	now := time.Now().UTC().Format(time.RFC3339)
	for _, u := range []string{"s1", "s2", "s3", "s4"} {
		queueParty(t, database, "q"+u, u, "squad4", now)
	}
	if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 0 {
		t.Fatalf("squad of 4 into a 1 v 1: placed %d (err %v), want 0 (would be 5 v 1)", placed, err)
	}

	// A solo late joiner still fills a 1 v 1 (2 v 1 is a difference of 1).
	queuePlayer(t, database, "qsolo3", "solo3", "TDM", now)
	if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 1 {
		t.Fatalf("solo into a 1 v 1: placed %d (err %v), want 1", placed, err)
	}
}

// A squad's own match: late solo joiners go to the other side, which only
// makes it more even.
func TestBackfillFillsTheSideAgainstASquad(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 16)
	m.BackfillWindow = 3 * time.Minute
	m.BackfillModes = map[string]bool{"TDM": true}
	addRunningMatch(t, m, "squad", "TDM", 1, 30*time.Second, true,
		map[string]int{"s1": 1, "s2": 1, "s3": 1, "s4": 1})
	now := time.Now().UTC().Format(time.RFC3339)
	queuePlayer(t, database, "qa", "a", "TDM", now)
	queuePlayer(t, database, "qb", "b", "TDM", now)
	if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 2 {
		t.Fatalf("two solos into a 4 v 0: placed %d (err %v), want 2", placed, err)
	}
	teams := slotTeams(t, database)
	if teams["a"] != 2 || teams["b"] != 2 {
		t.Errorf("solos not on the squad's opposing side: %v", teams)
	}
}

func TestBackfillKeepsBalance(t *testing.T) {
	for _, c := range []struct {
		t1, t2, team, n int
		want            bool
	}{
		{1, 1, 1, 4, false}, // 5 v 1
		{1, 1, 1, 1, true},  // 2 v 1
		{1, 1, 1, 2, false}, // 3 v 1
		{1, 0, 2, 2, true},  // 1 v 2
		{4, 0, 2, 1, true},  // 4 v 1: better than 4 v 0
		{4, 1, 2, 3, true},  // 4 v 4
		{2, 2, 1, 2, false}, // 4 v 2
	} {
		if got := backfillKeepsBalance(c.t1, c.t2, c.team, c.n); got != c.want {
			t.Errorf("%d v %d, +%d on team %d: %v, want %v", c.t1, c.t2, c.n, c.team, got, c.want)
		}
	}
}
