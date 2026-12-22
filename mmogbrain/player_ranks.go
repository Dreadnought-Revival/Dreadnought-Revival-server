package main

import (
	"database/sql"
	"fmt"

	"github.com/sirupsen/logrus"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/handlers"
)

// rankForXP is the rank a total XP is worth on the ladder
// (handlers.RankXPThreshold) and the XP into the next rank.
func rankForXP(total int32) (rank, into int32) {
	rank, into = 1, max(total, 0)
	for {
		step := handlers.RankXPThreshold(rank + 1)
		if step <= 0 || into < step {
			return rank, into
		}
		into -= step
		rank++
	}
}

// syncPlayerRanks puts every stored rank in line with the player's total XP.
// Results only ever add to current_rank, so after a change of the ladder
// (2026-12-22, all steps x10) the stored ranks would stay on the old one while
// the client, which works its rank out from the XP, shows the new. The XP itself
// is never touched, and neither is updated_at (the dashboard's "last seen").
func syncPlayerRanks(database *sql.DB) (changed int, err error) {
	if database == nil {
		return 0, nil
	}
	type fix struct {
		pid        string
		rank, into int32
	}
	var fixes []fix
	rows, err := database.Query(`SELECT user_id, current_xp, current_rank, rank_xp FROM player_state`)
	if err != nil {
		return 0, fmt.Errorf("sync ranks: %w", err)
	}
	for rows.Next() {
		var pid string
		var xp, rank, into int32
		if err := rows.Scan(&pid, &xp, &rank, &into); err != nil {
			_ = rows.Close()
			return 0, fmt.Errorf("sync ranks: %w", err)
		}
		if r, i := rankForXP(xp); r != rank || i != into {
			fixes = append(fixes, fix{pid, r, i})
		}
	}
	err = rows.Err()
	_ = rows.Close() // before the writes: there is one connection
	if err != nil {
		return 0, fmt.Errorf("sync ranks: %w", err)
	}
	if len(fixes) == 0 {
		return 0, nil
	}
	tx, err := database.Begin()
	if err != nil {
		return 0, fmt.Errorf("sync ranks: %w", err)
	}
	defer func() { _ = tx.Rollback() }()
	for _, f := range fixes {
		if _, err := tx.Exec(`UPDATE player_state SET current_rank=?, rank_xp=? WHERE user_id=?`, f.rank, f.into, f.pid); err != nil {
			return 0, fmt.Errorf("sync ranks: %w", err)
		}
	}
	if err := tx.Commit(); err != nil {
		return 0, fmt.Errorf("sync ranks: %w", err)
	}
	return len(fixes), nil
}

func syncPlayerRanksAtStart(database *sql.DB) {
	n, err := syncPlayerRanks(database)
	if err != nil {
		logrus.WithError(err).Error("ranks: stored ranks not brought in line with the XP")
		return
	}
	logrus.WithField("changed", n).Info("ranks: stored ranks match the XP ladder")
}
