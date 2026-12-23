// Package savefile is the one-way save copy for offline mode: the server
// writes a player's own game data into a File (GET /launcher/save,
// save_export.go) and the offline supervisor on that player's PC reads it
// into a local database (cmd/offline-server). The server has no code that
// reads a File back: the importer lives in the supervisor only.
package savefile

import (
	"context"
	"database/sql"
	"encoding/base64"
	"fmt"
	"strings"
	"time"
)

const (
	Format  = "dreadnought-revival-save"
	Version = 1
	// MaxBytes bounds a save a reader accepts. A long-time player's copy is
	// well under 2 MB (the largest stats history on 2026-12-23 was 11,072 rows).
	MaxBytes = 32 << 20
)

// Table is one exported table: the columns are an allow list, so a column
// added to the database later is not in a save until it is named here.
type Table struct {
	Name    string
	Columns []string
	// Blobs are the columns holding bytes (base64 in the file).
	Blobs []string
	// Where narrows the player's rows further.
	Where string
}

// Tables is everything a save holds, all of it the player's own game data,
// selected by user_id. user_id itself is never written: the reader gives the
// rows its local player id.
var Tables = []Table{
	{Name: "player_state", Columns: []string{"soft_currency", "premium_currency", "free_xp", "current_xp", "current_rank", "rank_xp", "display_name", "display_info", "login_streak", "last_login_date", "name_changed_at"}},
	{Name: "player_fleets", Columns: []string{"fleet_id", "token", "display_name", "fleet_type", "active", "flagship_ship_id", "flagship_loadout_id", "flagship_loadout_index"}},
	{Name: "player_ship_loadouts", Columns: []string{"loadout_id", "native_loadout_id", "precast_loadout_id", "ship_id", "loadout_index", "loadout_name", "position", "active", "weapon_primary_id", "weapon_secondary_id", "ability_primary_id", "ability_secondary_id", "ability_perimeter_id", "ability_internal_id", "perk_com_id", "perk_weapon_id", "perk_navigation_id", "perk_engineer_id", "display_info"}},
	// After the fleets and loadouts it refers to: a reader inserts in this
	// order and the database checks the references.
	{Name: "player_fleet_loadouts", Columns: []string{"fleet_id", "position", "loadout_id"}},
	{Name: "player_ship_loadout_variants", Columns: []string{"loadout_id", "slot", "loadout_name", "weapon_primary_id", "weapon_secondary_id", "ability_primary_id", "ability_secondary_id", "ability_perimeter_id", "ability_internal_id", "perk_com_id", "perk_weapon_id", "perk_navigation_id", "perk_engineer_id", "display_info"}},
	{Name: "player_purchases", Columns: []string{"item_id", "item_type", "price_paid", "currency", "purchased_at", "research_xp"}},
	{Name: "player_ship_xp", Columns: []string{"ship_id", "xp"}},
	{Name: "player_membership", Columns: []string{"expires_at"}},
	{Name: "player_faction_reputation", Columns: []string{"faction_id", "reputation"}},
	{Name: "player_season_progress", Columns: []string{"season_id", "xp", "level"}},
	{Name: "player_stats_counters", Columns: []string{"counter_id", "counter_sub_id", "value"}},
	{Name: "player_ribbons", Columns: []string{"ribbon_type", "count"}},
	{Name: "player_career_claims", Columns: []string{"goal_id", "claimed_stages"}},
	{Name: "player_contracts", Columns: []string{"contract_id", "state", "progress", "completed_at", "payload"}},
	{Name: "player_contract_state", Columns: []string{"state_id", "last_assignment", "last_replace"}},
	{Name: "player_daily_contracts", Columns: []string{"slot", "quest_id", "difficulty", "target", "progress", "reward", "state", "assigned_at", "completed_at", "paid", "gp_paid"}},
	{Name: "player_officers", Columns: []string{"officer_id", "payload"}},
	// The client's own tutorial/onboarding blobs (SGD, SCtA).
	{Name: "player_save_blobs", Columns: []string{"slot", "data"}, Blobs: []string{"data"}},
	{Name: "player_pve_progress", Columns: []string{"mode", "highest_wave", "total_waves", "boss_kills", "total_kills", "best_score"}},
	{Name: "player_boss_kills", Columns: []string{"boss_id", "kill_count", "first_kill", "last_kill"}},
	{Name: "player_ai_preferences", Columns: []string{"difficulty", "ai_behavior", "spawn_rate", "boss_frequency"}},
	{Name: "battle_results", Columns: []string{"match_id", "team", "outcome", "kills", "deaths", "assists", "damage", "credits", "xp", "created_at", "fleet_type"}},
	// "check_..." rows are the server's fair-play measurements
	// (fair_play_checks.go), not the player's progress: they stay.
	{Name: "battle_result_stats", Columns: []string{"match_id", "stat", "value"}, Where: `stat NOT LIKE 'check\_%' ESCAPE '\'`},
	{Name: "havoc_runs", Columns: []string{"match_id", "score", "waves", "created_at"}},
	{Name: "havoc_reward_claims", Columns: []string{"week_start", "reward", "match_id", "created_at"}},
}

// File is a save as it travels: the launcher stores it unchanged.
type File struct {
	Format     string          `json:"format"`
	Version    int             `json:"version"`
	ExportedAt string          `json:"exported_at"`
	Data       map[string]Rows `json:"tables"`
}

// Rows is one table's rows, values in the order of Columns.
type Rows struct {
	Columns []string `json:"columns"`
	Rows    [][]any  `json:"rows"`
}

// ErrNoPlayer: the account has never played, so there is nothing to copy.
var ErrNoPlayer = fmt.Errorf("no saved progress for this account")

// Export reads one player's save. It only reads: the transaction is rolled
// back, and it never seeds a new player.
func Export(ctx context.Context, database *sql.DB, userID string) (*File, error) {
	tx, err := database.BeginTx(ctx, nil)
	if err != nil {
		return nil, fmt.Errorf("begin export: %w", err)
	}
	defer func() { _ = tx.Rollback() }()

	f := &File{Format: Format, Version: Version, ExportedAt: time.Now().UTC().Format(time.RFC3339), Data: map[string]Rows{}}
	for _, t := range Tables {
		rows, err := exportTable(ctx, tx, t, userID)
		if err != nil {
			return nil, fmt.Errorf("export %s: %w", t.Name, err)
		}
		f.Data[t.Name] = rows
	}
	if len(f.Data["player_state"].Rows) == 0 {
		return nil, ErrNoPlayer
	}
	return f, nil
}

func exportTable(ctx context.Context, tx *sql.Tx, t Table, userID string) (Rows, error) {
	// Names come from Tables above, never from a request.
	query := `SELECT ` + strings.Join(t.Columns, ",") + ` FROM ` + t.Name + ` WHERE user_id=?`
	if t.Where != "" {
		query += ` AND ` + t.Where
	}
	rs, err := tx.QueryContext(ctx, query, userID)
	if err != nil {
		return Rows{}, err
	}
	defer func() { _ = rs.Close() }()

	out := Rows{Columns: t.Columns, Rows: [][]any{}}
	for rs.Next() {
		values := make([]any, len(t.Columns))
		targets := make([]any, len(values))
		for i := range values {
			targets[i] = &values[i]
		}
		if err := rs.Scan(targets...); err != nil {
			return Rows{}, err
		}
		for i, v := range values {
			switch b := v.(type) {
			case []byte:
				if t.IsBlob(t.Columns[i]) {
					values[i] = base64.StdEncoding.EncodeToString(b)
				} else {
					values[i] = string(b)
				}
			case time.Time:
				// The driver parses DATETIME columns; keep SQLite's own form.
				values[i] = b.UTC().Format("2006-01-02 15:04:05")
			}
		}
		out.Rows = append(out.Rows, values)
	}
	return out, rs.Err()
}

// IsBlob reports whether a column holds bytes.
func (t Table) IsBlob(column string) bool {
	for _, c := range t.Blobs {
		if c == column {
			return true
		}
	}
	return false
}
