package main

import (
	"database/sql"
	"strings"

	"github.com/sirupsen/logrus"
)

// player_state.last_seen: when a player was last in the game (UTC, SQLite
// text). Set at login and, with every metrics sample, for everyone online, so
// it is at most one sample old when they leave. The dashboard read updated_at
// for this until 2026-12-22, which every balance change moves: after a credit
// grant to all accounts, 849 of 1,138 were "last seen" in the same minute.

func markPlayerSeen(database *sql.DB, pid string) {
	if database == nil {
		return
	}
	if _, err := database.Exec(`UPDATE player_state SET last_seen=datetime('now') WHERE user_id=?`, pid); err != nil {
		logrus.WithError(err).Warn("last seen: not stored at login")
	}
}

func markOnlinePlayersSeen(database *sql.DB) {
	online := socialHubInstance.onlinePlayers()
	if database == nil || len(online) == 0 {
		return
	}
	args := make([]any, len(online))
	for i, p := range online {
		args[i] = normalizedPlayerStatePID(p.PID)
	}
	if _, err := database.Exec(`UPDATE player_state SET last_seen=datetime('now') WHERE user_id IN (?`+
		strings.Repeat(",?", len(args)-1)+`)`, args...); err != nil {
		logrus.WithError(err).Warn("last seen: not stored for the online players")
	}
}
