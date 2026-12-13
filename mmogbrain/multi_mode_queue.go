package main

import (
	"database/sql"
	"slices"
	"strings"
	"unicode"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/matchmaker"
)

// multiModeQueueChoice picks the queue for a request that names several
// modes.
//
// With more than one mode ticked in the client's mode selection,
// YA_EnterMatchmaking carries them in "GameTypes" as ONE string, separated by
// spaces (captured 2026-12-13: "Onslaught TDM", "TDM BC TurboTDM", all eight
// "Onslaught TDM TE TER PodTDM HAVOC BC TurboTDM"). The server took the whole
// string as a mode name and answered "invalid_gametype" -- 8 requests that
// day, an operator test among them ("I get invalid game type").
//
// The matchmaker keeps one queue per mode, so the player goes into ONE of the
// named modes: the one with the most players already waiting, for the
// quickest match; on a tie TDM when it is named (the busiest mode), else the
// first named. GUESS: the original backend matched such a player into any of
// the named modes; we have no record of how it chose.
//
// "" when the string names no valid mode.
func multiModeQueueChoice(database *sql.DB, raw string) (string, []string) {
	var modes []string
	for _, f := range strings.FieldsFunc(raw, func(r rune) bool { return unicode.IsSpace(r) || r == ',' || r == ';' }) {
		if matchmaker.IsWildcardGameMode(f) || !matchmaker.ValidGameMode(f) {
			continue
		}
		if m := matchmaker.NormalizeGameMode(f); !slices.Contains(modes, m) {
			modes = append(modes, m)
		}
	}
	if len(modes) == 0 {
		return "", nil
	}
	waiting := map[string]int{}
	if database != nil {
		if rows, err := database.Query(`SELECT game_mode, COUNT(*) FROM queue_entries WHERE status='waiting' GROUP BY game_mode`); err == nil {
			for rows.Next() {
				var m string
				var n int
				if rows.Scan(&m, &n) == nil {
					waiting[m] = n
				}
			}
			_ = rows.Close()
		}
	}
	best := modes[0]
	if slices.Contains(modes, matchmaker.DefaultGameMode) {
		best = matchmaker.DefaultGameMode
	}
	for _, m := range modes {
		if waiting[m] > waiting[best] {
			best = m
		}
	}
	return best, modes
}

// isMultiModeRequest reports whether a requested mode string names several.
func isMultiModeRequest(gameMode string) bool {
	return strings.ContainsAny(strings.TrimSpace(gameMode), " \t,;")
}
