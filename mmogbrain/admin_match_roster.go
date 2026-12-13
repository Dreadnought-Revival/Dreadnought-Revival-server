package main

import (
	"bufio"
	"database/sql"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

// Who started a battle server and who joined it later (operator request
// 2026-12-13), for the Battle servers overview and the match page.
//
// match_members keeps every player ever assigned to a match, with the time
// (match_slots loses a player who leaves; migrations 90-93, so matches from
// 2026-12-11 on). A player assigned after the battle server reported ready
// joined later: the matchmaker adds late joiners only to ready servers
// (matchmaker/backfill.go). Everyone before that came with the match -- the
// queue group the server was started for. Measured 2026-12-13: 617
// assignments before ready (0-21 s after creation), 89 after (21-180 s, the
// 3-minute backfill window).

type adminRosterEntry struct {
	PID       string `json:"pid"`
	Name      string `json:"name"`
	Team      int    `json:"team"`
	Assigned  string `json:"assigned"`            // added to the match (UTC, RFC3339)
	Late      bool   `json:"late"`                // joined after the start
	Connected string `json:"connected,omitempty"` // first login on the battle server (battle log)
	Left      string `json:"left,omitempty"`      // last time it left (battle log)
	Logins    int    `json:"logins,omitempty"`    // logins on the battle server (more than 1: reconnects)
}

// adminMatchRoster lists a match's players in the order they were assigned.
func adminMatchRoster(database *sql.DB, matchID string) []adminRosterEntry {
	out := []adminRosterEntry{}
	if database == nil || matchID == "" {
		return out
	}
	rows, err := database.Query(`SELECT mm.user_id, COALESCE(p.display_name,''), mm.added_at,
		CASE WHEN m.server_ready_at IS NOT NULL AND julianday(mm.added_at) > julianday(m.server_ready_at) THEN 1 ELSE 0 END,
		COALESCE(s.team, (SELECT b.team FROM battle_results b WHERE m.battle_match_id<>'' AND b.match_id=m.battle_match_id AND b.user_id=mm.user_id LIMIT 1), 0)
		FROM match_members mm
		JOIN matches m ON m.id=mm.match_id
		LEFT JOIN player_state p ON p.user_id=mm.user_id
		LEFT JOIN match_slots s ON s.match_id=mm.match_id AND s.user_id=mm.user_id
		WHERE mm.match_id=? ORDER BY mm.added_at, mm.user_id LIMIT 200`, matchID)
	if err != nil {
		return out
	}
	defer func() { _ = rows.Close() }()
	for rows.Next() {
		var e adminRosterEntry
		var added string
		var late int
		if rows.Scan(&e.PID, &e.Name, &added, &late, &e.Team) != nil {
			continue
		}
		e.Name = adminShownName(e.Name)
		if t, err := time.Parse("2006-01-02 15:04:05", added); err == nil {
			e.Assigned = t.UTC().Format(time.RFC3339)
		} else {
			e.Assigned = added
		}
		e.Late = late == 1
		out = append(out, e)
	}
	return out
}

var (
	// "[2026.12.13-20.46.28:025][587]LogNet: Login request: /Game/Maps/Launch_P?DNPID=<pid>?..." (engine time, UTC)
	rosterLoginRE = regexp.MustCompile(`\[(\d{4}\.\d\d\.\d\d-\d\d\.\d\d\.\d\d):\d+\]\[ *\d+\]LogNet: Login request: \S*?DNPID=([0-9a-f]{32})`)
	// "reputation: controller 000000005D940000 (pid <pid>) ..." -- which controller is whose
	rosterCtrlRE = regexp.MustCompile(`controller ([0-9A-F]{8,16}) \(pid ([0-9a-f]{32})\)`)
	// "[dn-host-loadout] 21:45:14.274 left: controller 000000005D940000 is no longer in the match" (host local time)
	rosterLeftRE = regexp.MustCompile(`\[dn-host-loadout\] (\d\d:\d\d:\d\d)\.\d+ left: controller ([0-9A-F]{8,16}) is no longer in the match`)
)

// adminBattleLogPresence reads a battle log for each player's logins and
// last leave. name is a plain file name in run/battle-logs
// ("battle-20261213-214603-port7902.log", local start time).
func adminBattleLogPresence(name string, roster []adminRosterEntry) {
	if name == "" || len(roster) == 0 || strings.ContainsAny(name, `/\`) {
		return
	}
	start, err := time.ParseInLocation("20060102-150405", strings.TrimPrefix(strings.SplitN(name, "-port", 2)[0], "battle-"), time.Local)
	if err != nil {
		return
	}
	f, err := os.Open(filepath.Join("run", "battle-logs", name))
	if err != nil {
		return
	}
	defer func() { _ = f.Close() }()
	byPID := map[string]*adminRosterEntry{}
	for i := range roster {
		byPID[roster[i].PID] = &roster[i]
	}
	ctrl := map[string]string{}
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	for sc.Scan() {
		line := sc.Text()
		for _, m := range rosterLoginRE.FindAllStringSubmatch(line, -1) {
			if e := byPID[m[2]]; e != nil {
				e.Logins++
				if e.Connected == "" {
					if t, err := time.ParseInLocation("2006.01.02-15.04.05", m[1], time.UTC); err == nil {
						e.Connected = t.Format(time.RFC3339)
					}
				}
			}
		}
		for _, m := range rosterCtrlRE.FindAllStringSubmatch(line, -1) {
			ctrl[m[1]] = m[2]
		}
		for _, m := range rosterLeftRE.FindAllStringSubmatch(line, -1) {
			e := byPID[ctrl[m[2]]]
			if e == nil {
				continue
			}
			clock, err := time.ParseInLocation("15:04:05", m[1], time.Local)
			if err != nil {
				continue
			}
			t := time.Date(start.Year(), start.Month(), start.Day(), clock.Hour(), clock.Minute(), clock.Second(), 0, time.Local)
			if t.Before(start.Add(-time.Minute)) { // past midnight
				t = t.AddDate(0, 0, 1)
			}
			e.Left = t.UTC().Format(time.RFC3339)
		}
	}
}
