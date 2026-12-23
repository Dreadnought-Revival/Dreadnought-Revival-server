package matchmaker

import (
	"testing"
	"time"
)

func addRunningMatch(t *testing.T, m *Matchmaker, id, mode string, fleetType int, age time.Duration, ready bool, slots map[string]int) {
	t.Helper()
	created := time.Now().UTC().Add(-age).Format(time.RFC3339)
	var readyAt any
	if ready {
		readyAt = created
	}
	if _, err := m.DB.Exec(`INSERT INTO matches(id,game_mode,map,status,created_at,started_at,server_ready_at,fleet_type) VALUES(?,?,'X','active',?,?,?,?)`,
		id, mode, created, created, readyAt, fleetType); err != nil {
		t.Fatal(err)
	}
	for user, team := range slots {
		if _, err := m.DB.Exec(`INSERT INTO match_slots(match_id,user_id,team) VALUES(?,?,?)`, id, user, team); err != nil {
			t.Fatal(err)
		}
	}
}

// A player who queues while another plays alone joins that match, on the
// other team, instead of getting a second private match.
func TestBackfillJoinsARunningMatch(t *testing.T) {
	database := pvpTestDB(t)
	m, spawns := pvpMatchmaker(t, database, 10)
	m.BackfillWindow = 3 * time.Minute
	m.BackfillModes = map[string]bool{"TDM": true}
	addRunningMatch(t, m, "running", "TDM", 1, 40*time.Second, true, map[string]int{"first": 1})
	queuePlayer(t, database, "q1", "second", "TDM", time.Now().UTC().Format(time.RFC3339))

	if err := m.tick(); err != nil {
		t.Fatal(err)
	}
	teams := map[string]int{}
	rows, _ := database.Query(`SELECT user_id, team FROM match_slots WHERE match_id='running'`)
	for rows.Next() {
		var u string
		var team int
		_ = rows.Scan(&u, &team)
		teams[u] = team
	}
	_ = rows.Close()
	if teams["second"] != 2 {
		t.Errorf("slots %v: want the second player in the running match on team 2", teams)
	}
	if *spawns != 0 {
		t.Errorf("%d new battle servers started; the running match had room", *spawns)
	}
	var queued int
	_ = database.QueryRow(`SELECT COUNT(*) FROM queue_entries`).Scan(&queued)
	if queued != 0 {
		t.Errorf("%d queue entries left", queued)
	}
}

// No backfill into a match of another fleet, an old one, one whose host is
// not ready, a full one, or an empty one: those start a new match.
func TestBackfillOnlyIntoAFittingMatch(t *testing.T) {
	cases := []struct {
		name     string
		fleet    int
		age      time.Duration
		ready    bool
		slots    map[string]int
		capacity int
	}{
		{"other fleet", 2, 30 * time.Second, true, map[string]int{"a": 1}, 10},
		{"too old", 1, 10 * time.Minute, true, map[string]int{"a": 1}, 10},
		{"host not ready", 1, 30 * time.Second, false, map[string]int{"a": 1}, 10},
		{"full", 1, 30 * time.Second, true, map[string]int{"a": 1, "b": 2}, 2},
		{"empty", 1, 30 * time.Second, true, map[string]int{}, 10},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			database := pvpTestDB(t)
			m, _ := pvpMatchmaker(t, database, c.capacity)
			m.BackfillWindow = 3 * time.Minute
			m.BackfillModes = map[string]bool{"TDM": true}
			addRunningMatch(t, m, "running", "TDM", c.fleet, c.age, c.ready, c.slots)
			queuePlayer(t, database, "q1", "new", "TDM", time.Now().UTC().Format(time.RFC3339))
			if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 0 {
				t.Errorf("placed %d (err %v), want 0", placed, err)
			}
		})
	}
}

// A squad goes in whole, on one team, or not at all.
func TestBackfillKeepsASquadTogether(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 4)
	m.BackfillWindow = 3 * time.Minute
	m.BackfillModes = map[string]bool{"TDM": true}
	// 1 v 0 (was 1 v 1 until 2026-12-11: putting the squad there made it
	// 3 v 1, which a late join may no longer do -- TestBackfillKeepsTeamsEven).
	addRunningMatch(t, m, "running", "TDM", 1, 30*time.Second, true, map[string]int{"a": 1})
	now := time.Now().UTC().Format(time.RFC3339)
	queueParty(t, database, "q1", "leader", "sq", now)
	queueParty(t, database, "q2", "member", "sq", now)
	if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 2 {
		t.Fatalf("placed %d (err %v), want the squad of 2", placed, err)
	}
	teams := slotTeams(t, database)
	if teams["leader"] != teams["member"] || teams["leader"] != 2 {
		t.Errorf("squad split or on the full side: %v", teams)
	}

	// Now full (4/4): a third squad member's party of 2 does not fit.
	queueParty(t, database, "q3", "x", "sq2", now)
	queueParty(t, database, "q4", "y", "sq2", now)
	if placed, _ := m.backfill("TDM", 1, 1, false); placed != 0 {
		t.Errorf("placed %d into a full match", placed)
	}
}

// Only the listed modes take late joiners: a round or wave mode has no way to
// take one in yet.
func TestBackfillOnlyInListedModes(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 10)
	m.BackfillWindow = 3 * time.Minute
	m.BackfillModes = map[string]bool{"TDM": true}
	addRunningMatch(t, m, "te", "TE", 1, 30*time.Second, true, map[string]int{"a": 1})
	addRunningMatch(t, m, "tdm", "TDM", 1, 30*time.Second, true, map[string]int{"b": 1})
	now := time.Now().UTC().Format(time.RFC3339)
	queuePlayer(t, database, "q1", "late-te", "TE", now)
	queuePlayer(t, database, "q2", "late-tdm", "TDM", now)
	if placed, err := m.backfill("TE", 1, 1, false); err != nil || placed != 0 {
		t.Errorf("TE: placed %d (err %v), want 0", placed, err)
	}
	if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 1 {
		t.Errorf("TDM: placed %d (err %v), want 1", placed, err)
	}
}

// A match that has reported a result is over, even while its host is still
// up: nobody is sent into it. A later round on the same host counts too.
func TestBackfillSkipsAMatchWithAResult(t *testing.T) {
	for _, resultID := range []string{"dn-match-7", "dn-match-7-r2"} {
		t.Run(resultID, func(t *testing.T) {
			database := pvpTestDB(t)
			m, _ := pvpMatchmaker(t, database, 10)
			m.BackfillWindow = 3 * time.Minute
			m.BackfillModes = map[string]bool{"TDM": true}
			addRunningMatch(t, m, "running", "TDM", 1, 30*time.Second, true, map[string]int{"a": 1})
			if _, err := database.Exec(`UPDATE matches SET battle_match_id='dn-match-7' WHERE id='running'`); err != nil {
				t.Fatal(err)
			}
			queuePlayer(t, database, "q1", "late", "TDM", time.Now().UTC().Format(time.RFC3339))
			// Another match's result changes nothing.
			if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id) VALUES('dn-match-70','z')`); err != nil {
				t.Fatal(err)
			}
			if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id) VALUES(?,'a')`, resultID); err != nil {
				t.Fatal(err)
			}
			if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 0 {
				t.Errorf("placed %d (err %v) into a finished match", placed, err)
			}
			if _, err := database.Exec(`DELETE FROM battle_results WHERE match_id=?`, resultID); err != nil {
				t.Fatal(err)
			}
			if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 1 {
				t.Errorf("placed %d (err %v), want 1 once only another match has a result", placed, err)
			}
		})
	}
}

// PvP queues always tell the battle server their team size (the host's own
// is 8 a side, so a 5-human TDM ran 8 against 8); co-op queues only when set.
func TestHostTeamSize(t *testing.T) {
	for _, q := range []string{"TDM", "PodTDM", "TE", "TER", "Territory", "Onslaught"} {
		if size, max := HostTeamSize(q); size != 8 || max != 16 {
			t.Errorf("%s: %d/%d, want 8/16 (8 against 8)", q, size, max)
		}
	}
	for _, q := range []string{"BC", "TM", PvEGameMode, HavocGameMode} {
		if size, max := HostTeamSize(q); size != 0 || max != 0 {
			t.Errorf("%s (co-op, default): %d/%d, want 0/0 (host keeps its own)", q, size, max)
		}
	}
	n := 7
	SetTeamSizeOverride("BC", &n)
	defer SetTeamSizeOverride("BC", nil)
	if size, max := HostTeamSize("BC"); size != 7 || max != 7 {
		t.Errorf("BC set to 7: %d/%d, want 7/7", size, max)
	}
	n3 := 3
	SetTeamSizeOverride("TDM", &n3)
	defer SetTeamSizeOverride("TDM", nil)
	if size, max := HostTeamSize("TDM"); size != 3 || max != 6 {
		t.Errorf("TDM set to 3: %d/%d, want 3/6", size, max)
	}
}

// Onslaught is two teams of players (each with its own AI ships), so its
// players alternate sides like TDM; the co-op modes keep every human on team 1.
func TestOnslaughtPlayersSplitIntoTwoTeams(t *testing.T) {
	if TeamsIn("Onslaught") != 2 {
		t.Fatalf("Onslaught: %d teams, want 2", TeamsIn("Onslaught"))
	}
	for i, want := range []int{1, 2, 1, 2, 1} {
		if got := matchTeam("Onslaught", i); got != want {
			t.Errorf("Onslaught player %d: team %d, want %d", i, got, want)
		}
	}
	for _, q := range []string{"BC", "TM", PvEGameMode, HavocGameMode} {
		if TeamsIn(q) != 1 || matchTeam(q, 1) != 1 {
			t.Errorf("%s: want one team of humans", q)
		}
	}
}

// A custom room's match takes nobody from the queue: its host chose who plays.
func TestBackfillSkipsCustomMatches(t *testing.T) {
	database := pvpTestDB(t)
	m, _ := pvpMatchmaker(t, database, 10)
	m.BackfillWindow = 3 * time.Minute
	m.BackfillModes = map[string]bool{"TDM": true}
	addRunningMatch(t, m, "room", "TDM", 1, 30*time.Second, true, map[string]int{"host": 1})
	if _, err := database.Exec(`UPDATE matches SET custom=1 WHERE id='room'`); err != nil {
		t.Fatal(err)
	}
	queuePlayer(t, database, "q1", "stranger", "TDM", time.Now().UTC().Format(time.RFC3339))
	if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != 0 {
		t.Fatalf("placed %d (err %v) into a custom match", placed, err)
	}
}

// A match whose countdown is running out takes nobody: a client that loads
// then never gets its ship selection (issue #7). Before and after, it does.
func TestBackfillSkipsTheEndOfTheCountdown(t *testing.T) {
	for _, c := range []struct {
		age  time.Duration
		want int
	}{
		{30 * time.Second, 1},
		{backfillCountdownFrom + 2*time.Second, 0},
		{backfillCountdownTo - 2*time.Second, 0},
		{backfillCountdownTo + 2*time.Second, 1},
	} {
		database := pvpTestDB(t)
		m, _ := pvpMatchmaker(t, database, 10)
		m.BackfillWindow = 3 * time.Minute
		m.BackfillModes = map[string]bool{"TDM": true}
		addRunningMatch(t, m, "running", "TDM", 1, c.age, true, map[string]int{"first": 1})
		queuePlayer(t, database, "q1", "second", "TDM", time.Now().UTC().Format(time.RFC3339))
		if placed, err := m.backfill("TDM", 1, 1, false); err != nil || placed != c.want {
			t.Errorf("host ready %v ago: placed %d (err %v), want %d", c.age, placed, err, c.want)
		}
	}
}
