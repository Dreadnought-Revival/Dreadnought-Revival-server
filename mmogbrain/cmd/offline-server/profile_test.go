package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	mmogdb "github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/db"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/savefile"
)

const serverPlayer = "cccccccccccccccccccccccccccccccc"

func execSQL(t *testing.T, database *sql.DB, query string, args ...any) {
	t.Helper()
	if _, err := database.Exec(query, args...); err != nil {
		t.Fatalf("%s: %v", query, err)
	}
}

// serverSave writes the copy a server would send for a made-up player.
func serverSave(t *testing.T, path, name string, credits int) {
	t.Helper()
	database, err := mmogdb.Open(filepath.Join(t.TempDir(), "server.db"))
	if err != nil {
		t.Fatal(err)
	}
	defer database.Close()
	p := serverPlayer
	execSQL(t, database, `INSERT INTO player_state(user_id,soft_currency,display_name) VALUES(?,?,?)`, p, credits, name)
	execSQL(t, database, `INSERT INTO player_fleets(user_id,fleet_id,token,display_name,fleet_type,active,flagship_ship_id,flagship_loadout_id,flagship_loadout_index) VALUES(?,1,'RecruitFleet','r',1,1,2,3,0)`, p)
	execSQL(t, database, `INSERT INTO player_ship_loadouts(user_id,loadout_id,native_loadout_id,precast_loadout_id,ship_id,loadout_index,loadout_name,position,active) VALUES(?,3,'n',3,2,0,'ship',0,1)`, p)
	execSQL(t, database, `INSERT INTO player_fleet_loadouts(user_id,fleet_id,position,loadout_id) VALUES(?,1,0,3)`, p)
	execSQL(t, database, `INSERT INTO player_purchases(user_id,item_id,item_type,currency) VALUES(?,33489271,'module','CR')`, p)
	execSQL(t, database, `INSERT INTO player_save_blobs(user_id,slot,data) VALUES(?,'SGD',?)`, p, []byte{0, 1, 2, 255})
	execSQL(t, database, `INSERT INTO player_ai_preferences(user_id,difficulty,ai_behavior,spawn_rate,boss_frequency) VALUES(?,'normal','normal',1.5,0.25)`, p)
	save, err := savefile.Export(context.Background(), database, p)
	if err != nil {
		t.Fatal(err)
	}
	raw, err := json.Marshal(save)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, raw, 0o600); err != nil {
		t.Fatal(err)
	}
}

func dbInt(t *testing.T, path, query string, args ...any) int {
	t.Helper()
	database, err := mmogdb.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer database.Close()
	var v int
	if err := database.QueryRow(query, args...).Scan(&v); err != nil {
		t.Fatalf("%s: %v", query, err)
	}
	return v
}

func TestImportedSaveIsTheLocalPlayers(t *testing.T) {
	data := t.TempDir()
	copyPath := filepath.Join(t.TempDir(), "server one.json")
	serverSave(t, copyPath, "Ada", 1234)

	p, err := openProfile(data, copyPath, "ignored")
	if err != nil {
		t.Fatal(err)
	}
	pid := protocol.NormalizePlayerPID(p.PlayerID)
	if p.Name != "synced-server_one" || p.Username != "Ada" || pid == "" || pid == serverPlayer || p.SaveDate == "" {
		t.Fatalf("profile %+v", p)
	}
	for query, want := range map[string]int{
		`SELECT soft_currency FROM player_state WHERE user_id=?`:                        1234,
		`SELECT count(*) FROM player_fleet_loadouts WHERE user_id=?`:                    1,
		`SELECT count(*) FROM player_purchases WHERE user_id=? AND item_id=33489271`:    1,
		`SELECT count(*) FROM player_save_blobs WHERE user_id=? AND data=x'000102ff'`:   1,
		`SELECT count(*) FROM player_ai_preferences WHERE user_id=? AND spawn_rate=1.5`: 1,
	} {
		if got := dbInt(t, p.DB, query, pid); got != want {
			t.Errorf("%s = %d, want %d", query, got, want)
		}
	}

	// Progress made offline stays while the copy is the same one...
	database, err := mmogdb.Open(p.DB)
	if err != nil {
		t.Fatal(err)
	}
	execSQL(t, database, `UPDATE player_state SET soft_currency=9999`)
	database.Close()
	again, err := openProfile(data, copyPath, "")
	if err != nil {
		t.Fatal(err)
	}
	if again.PlayerID != p.PlayerID || dbInt(t, again.DB, `SELECT soft_currency FROM player_state`) != 9999 {
		t.Error("the same copy was imported again")
	}
	// ...and a newer copy replaces it, for the same local player.
	serverSave(t, copyPath, "Ada", 5000)
	newer, err := openProfile(data, copyPath, "")
	if err != nil {
		t.Fatal(err)
	}
	if newer.PlayerID != p.PlayerID || dbInt(t, newer.DB, `SELECT soft_currency FROM player_state`) != 5000 {
		t.Error("the newer copy was not imported")
	}
}

// The copy is data. Names in it never reach the database as SQL, and a file
// that is not a readable save changes nothing.
func TestImportTakesNoNamesFromTheFile(t *testing.T) {
	data := t.TempDir()
	path := filepath.Join(t.TempDir(), "s.json")
	serverSave(t, path, "Ada", 1)
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var f map[string]any
	if err := json.Unmarshal(raw, &f); err != nil {
		t.Fatal(err)
	}
	tables := f["tables"].(map[string]any)
	tables["admin_bans"] = map[string]any{"columns": []string{"reason"}, "rows": [][]any{{"x"}}}
	tables["not a table"] = map[string]any{"columns": []string{"a"}, "rows": [][]any{{1}}}
	tables["player_ship_xp"] = map[string]any{
		"columns": []string{"ship_id", "xp", "user_id", "not a column"},
		"rows":    [][]any{{7, 8, "somebody-else", 1}},
	}
	write := func(v any) {
		raw, err := json.Marshal(v)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, raw, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	write(f)
	p, err := openProfile(data, path, "")
	if err != nil {
		t.Fatal(err)
	}
	pid := protocol.NormalizePlayerPID(p.PlayerID)
	if got := dbInt(t, p.DB, `SELECT xp FROM player_ship_xp WHERE user_id=? AND ship_id=7`, pid); got != 8 {
		t.Errorf("xp %d", got)
	}
	if n := dbInt(t, p.DB, `SELECT count(*) FROM admin_bans`); n != 0 {
		t.Error("a table outside the save was written")
	}

	for name, bad := range map[string]any{
		"not a save":    map[string]any{"format": "other"},
		"newer version": map[string]any{"format": savefile.Format, "version": savefile.Version + 1},
		"a bad value": map[string]any{"format": savefile.Format, "version": savefile.Version, "tables": map[string]any{
			"player_state": map[string]any{"columns": []string{"soft_currency"}, "rows": [][]any{{map[string]any{}}}}}},
	} {
		write(bad)
		if _, err := openProfile(data, path, ""); err == nil {
			t.Errorf("%s was imported", name)
		}
	}
	if got := dbInt(t, p.DB, `SELECT xp FROM player_ship_xp WHERE ship_id=7`); got != 8 {
		t.Error("a refused file changed the profile")
	}
}

func TestLocalProfile(t *testing.T) {
	data := t.TempDir()
	p, err := openProfile(data, "", "  New#Captain\n ")
	if err != nil {
		t.Fatal(err)
	}
	if p.Name != "local" || p.Username != "NewCaptain" {
		t.Fatalf("profile %+v", p)
	}
	again, err := openProfile(data, "", "another name")
	if err != nil || again.PlayerID != p.PlayerID || again.Username != "NewCaptain" {
		t.Fatalf("not the same profile: %+v %v", again, err)
	}
	if err := removeLocalProfile(data); err != nil {
		t.Fatal(err)
	}
	fresh, err := openProfile(data, "", "")
	if err != nil || fresh.PlayerID == p.PlayerID || fresh.Username != defaultCaptain {
		t.Fatalf("not a new profile: %+v %v", fresh, err)
	}
	if got := captainName(strings.Repeat("é", 50)); got != strings.Repeat("é", 32) {
		t.Errorf("long name %q", got)
	}
}

func TestOldMatchesAreEnded(t *testing.T) {
	path := filepath.Join(t.TempDir(), "p.db")
	database, err := mmogdb.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	execSQL(t, database, `INSERT INTO matches(id,game_mode,map,status) VALUES('m','TDM','x','active')`)
	execSQL(t, database, `INSERT INTO match_slots(match_id,user_id,team) VALUES('m','p',1)`)
	execSQL(t, database, `INSERT INTO queue_entries(id,user_id,game_mode,tier_min,tier_max,status) VALUES('q','p','TDM',1,5,'waiting')`)
	database.Close()
	if err := endOldMatches(path); err != nil {
		t.Fatal(err)
	}
	if n := dbInt(t, path, `SELECT (SELECT count(*) FROM matches WHERE status='active')+(SELECT count(*) FROM match_slots)+(SELECT count(*) FROM queue_entries)`); n != 0 {
		t.Errorf("%d rows of the last run are left", n)
	}
}

func TestTokenSignsInAsTheProfile(t *testing.T) {
	p := profile{PlayerID: "12345678-1234-1234-1234-123456789abc", Username: "Ada"}
	secret := []byte("s")
	token, err := signToken(secret, p, time.Now())
	if err != nil {
		t.Fatal(err)
	}
	pid, err := protocol.ExtractVerifiedPlayerPIDFromJWT(token, secret, "launcher")
	if err != nil || protocol.NormalizePlayerPID(pid) != "12345678123412341234123456789abc" {
		t.Fatalf("pid %q: %v", pid, err)
	}
}
