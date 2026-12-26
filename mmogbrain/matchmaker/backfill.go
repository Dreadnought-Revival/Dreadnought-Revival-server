package matchmaker

import (
	"database/sql"
	"fmt"
	"time"

	"github.com/sirupsen/logrus"
)

// Backfill: prefer a match with other players over a private one.
//
// Matches are auto-sized by who is idle (requiredMatchSize), so a player who
// queues while everyone else is in a battle starts a match alone, against
// bots -- and the next player to queue a minute later started ANOTHER one.
// Measured 2026-10-02: 77 of 124 matches in 24 h had one human.
//
// So before a new match is formed, waiting players join a match that is
// already running when one fits: same game mode and fleet type, its host has
// reported ready, it started less than BackfillWindow ago, it has at least one
// player in it and room for the whole party (PlayersPerMatch). The party goes
// on the side with fewer players (all on team 1 in co-op modes). The battle
// server takes late joiners: it is not told who may join, and the mod's bot
// balance gives a bot's place to each human who arrives.
//
// Which modes: only those in BackfillModes (main.go: TDM, Onslaught and BC by
// default). A player who joins a running match gets no orbit and no ship
// selection: the client reports ServerReadyForJoining with bFirstOrbitSpawn =
// 0 and the host spawns the active loadout at once. The host had none, so the
// first backfilled players (2026-10-03, 0 of 11) never got a ship. The
// battle-server mod's flagship drop-in (2026-11-08) fills that: all 10
// mid-match reconnects of 2026-11-11..15 spawned in their flagship, could
// switch ships at the next respawn and got a result (seen in TDM, Onslaught
// and BC). Not seen, so not listed: the round and wave modes (TE, Havoc) and
// Conquest.
//
// A match that has reported a result is over even while its host is still
// up (a player was sent into one two minutes after its end, 2026-11-13); it
// takes nobody.
//
// Nor, for part of it, a match whose pre-match countdown is running out
// (issue #7, measured 2026-12-23 on the host logs of 12-16..22). The client
// streams the arena for its orbit only while the countdown it receives
// (GameState +0x4E4) is above a threshold of its own (+0x1D88, checked in
// 0x3900E0), and nothing makes it look again: it sits in a loaded map with no
// ship selection until the player leaves. Joins that arrived in the last 15 s
// before the start failed 33 of 85 times, against 2 of 389 after it. The host
// starts about 75 s after it is ready, so no one is put in between
// backfillCountdownFrom and backfillCountdownTo; they form a match of their
// own, and after it the drop-in works again.
//
// GUESS: the window. The original game's join-in-progress rules are not
// known; 3 minutes keeps a joiner well inside a ~10 minute match.

// The age of a ready host, in which a late join lands in the end of its
// countdown (above). By the age of the slot when added, 50-70 s failed 28 of
// 83 times, every other 10 s step at most 5%. GUESS: the edges; a host that
// starts late (1 in 10 after 85 s) is not covered.
const (
	backfillCountdownFrom = 45 * time.Second
	backfillCountdownTo   = 75 * time.Second
)

// backfillMatch is a running match a waiting party could join.
type backfillMatch struct {
	id    string
	teams map[int]int // players per team
	total int
}

// backfill places the waiting parties of one queue bucket into running
// matches. It returns how many players it placed.
//
// The PvP-only pool (pvp_only.go) backfills only PvP-only matches, and the
// others only matches that are not.
func (m *Matchmaker) backfill(gameMode string, tierMin, fleetType int, pvpOnly bool) (int, error) {
	runMode := runnableGameMode(gameMode)
	if m.BackfillWindow <= 0 || !m.BackfillModes[runMode] {
		return 0, nil
	}
	groups, err := m.waitingGroups(gameMode, tierMin, fleetType, pvpOnly)
	if err != nil || len(groups) == 0 {
		return 0, err
	}
	now := time.Now().UTC()
	cutoff := now.Add(-m.BackfillWindow).Format(time.RFC3339)
	rows, err := m.DB.Query(`SELECT id, battle_match_id FROM matches
		WHERE status='active' AND custom=0 AND game_mode=? AND fleet_type=? AND pvp_only=? AND server_ready_at IS NOT NULL
		  AND datetime(created_at) >= datetime(?)
		  AND NOT (datetime(server_ready_at) <= datetime(?) AND datetime(server_ready_at) > datetime(?))
		ORDER BY created_at DESC`, runMode, fleetType, pvpOnly, cutoff,
		now.Add(-backfillCountdownFrom).Format(time.RFC3339), now.Add(-backfillCountdownTo).Format(time.RFC3339))
	if err != nil {
		return 0, err
	}
	var ids, battleIDs []string
	for rows.Next() {
		var id, battleID string
		if rows.Scan(&id, &battleID) == nil {
			ids = append(ids, id)
			battleIDs = append(battleIDs, battleID)
		}
	}
	_ = rows.Close()
	// Results and team counts AFTER the rows are closed: one database
	// connection.
	var matches []*backfillMatch
	for i, id := range ids {
		if battleIDs[i] != "" {
			// The mod reports a later round on the same host as "<id>-r<n>".
			var results int
			if err := m.DB.QueryRow(`SELECT COUNT(*) FROM battle_results WHERE match_id=? OR match_id LIKE ?||'-r%'`,
				battleIDs[i], battleIDs[i]).Scan(&results); err != nil {
				return 0, err
			}
			if results > 0 {
				continue
			}
		}
		bm := &backfillMatch{id: id, teams: map[int]int{}}
		trows, err := m.DB.Query(`SELECT team, COUNT(*) FROM match_slots WHERE match_id=? GROUP BY team`, id)
		if err != nil {
			return 0, err
		}
		for trows.Next() {
			var team, n int
			if trows.Scan(&team, &n) == nil {
				bm.teams[team] = n
				bm.total += n
			}
		}
		_ = trows.Close()
		if bm.total > 0 { // nobody left in it: the host is about to be reaped
			matches = append(matches, bm)
		}
	}
	if len(matches) == 0 {
		return 0, nil
	}

	pvp := matchTeam(runMode, 1) == 2
	maxPlayers := m.MaxPlayersFor(gameMode) // per queue (switches.go)
	placed := 0
	for _, g := range groups {
		if isPoolGroup(g) {
			continue // a pool always gets a match of its own, both teams (pool_party.go)
		}
		var target *backfillMatch
		team := 1
		for _, bm := range matches {
			if bm.total+len(g) > maxPlayers {
				continue
			}
			t := 1
			if pvp && bm.teams[2] < bm.teams[1] {
				t = 2
			}
			// A PvP late join must not tip the teams: the humans per side
			// may differ by at most 1 afterwards, or by no more than before.
			// A squad stays whole, so a squad of 4 put into a 1 v 1 made it
			// 5 v 1 (2026-12-11 19:43, players' report "4 squad and 2
			// randoms join, it's 5 against 1"; the side with more humans
			// won 345 of 395 uneven PvP matches that week). Such a squad
			// starts a match of its own instead, whose other side the next
			// late joiners then fill.
			if pvp && !backfillKeepsBalance(bm.teams[1], bm.teams[2], t, len(g)) {
				continue
			}
			if !m.mayJoinHost(bm.id, g) {
				continue
			}
			target, team = bm, t
			break
		}
		if target == nil {
			continue
		}
		m.addHostPlayers(target.id, g)
		for _, e := range g {
			if _, err := m.DB.Exec(`INSERT OR REPLACE INTO match_slots(match_id,user_id,team) VALUES(?,?,?)`, target.id, e.UserID, team); err != nil {
				return placed, fmt.Errorf("backfill slot for %s: %w", e.UserID, err)
			}
			if _, err := m.DB.Exec(`DELETE FROM queue_entries WHERE id=?`, e.ID); err != nil {
				return placed, fmt.Errorf("delete backfilled queue entry %s: %w", e.ID, err)
			}
		}
		target.teams[team] += len(g)
		target.total += len(g)
		placed += len(g)
		m.Log.WithFields(logrus.Fields{
			"match_id":   target.id,
			"game_mode":  runMode,
			"fleet_type": fleetType,
			"pvp_only":   pvpOnly,
			"players":    len(g),
			"team":       team,
			"in_match":   target.total,
		}).Info("matchmaker: backfilled a running match instead of starting a new one")
	}
	return placed, nil
}

// backfillKeepsBalance reports whether putting a group of n humans on team
// (1 or 2) of a match with t1 and t2 humans leaves the sides at most 1 apart,
// or no further apart than they were.
func backfillKeepsBalance(t1, t2, team, n int) bool {
	before := absInt(t1 - t2)
	if team == 1 {
		t1 += n
	} else {
		t2 += n
	}
	after := absInt(t1 - t2)
	return after <= 1 || after <= before
}

func absInt(v int) int {
	if v < 0 {
		return -v
	}
	return v
}

// remoteMatch is the host and battle server id of a match on a remote host.
func (m *Matchmaker) remoteMatch(matchID string) (hostID, battleMatchID string) {
	if m.Remote == nil {
		return "", ""
	}
	var h, b sql.NullString
	if err := m.DB.QueryRow(`SELECT host_id, battle_match_id FROM matches WHERE id=?`, matchID).Scan(&h, &b); err != nil {
		return "", ""
	}
	return h.String, b.String
}

// mayJoinHost: a party is not put into a match on its own host, nor on one
// that no longer takes players.
func (m *Matchmaker) mayJoinHost(matchID string, group []queueEntry) bool {
	hostID, _ := m.remoteMatch(matchID)
	return hostID == "" || m.Remote.JoinAllowed(hostID, userIDs(group))
}

// addHostPlayers gives late joiners of a remote match their ids for it.
func (m *Matchmaker) addHostPlayers(matchID string, group []queueEntry) {
	if hostID, battleMatchID := m.remoteMatch(matchID); hostID != "" {
		m.Remote.AddPlayers(battleMatchID, userIDs(group))
	}
}

func userIDs(group []queueEntry) []string {
	ids := make([]string, len(group))
	for i, e := range group {
		ids[i] = e.UserID
	}
	return ids
}
