package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

// Who started a match and who joined later, and their logins and leave
// from the battle log (operator request 2026-12-13). Made-up ids.
func TestAdminMatchRoster(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const a, b = "11111111111111111111111111111111", "22222222222222222222222222222222"
	if _, err := database.Exec(`INSERT INTO matches(id,game_mode,map,status,created_at,server_ready_at) VALUES('m1','TDM','X','active','2026-12-13T20:46:03Z','2026-12-13T20:46:40Z')`); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`INSERT INTO match_members(match_id,user_id,added_at) VALUES('m1',?,'2026-12-13 20:46:04'),('m1',?,'2026-12-13 20:49:30')`, a, b); err != nil {
		t.Fatal(err)
	}
	roster := adminMatchRoster(database, "m1")
	if len(roster) != 2 || roster[0].PID != a || roster[0].Late || roster[1].PID != b || !roster[1].Late {
		t.Fatalf("roster %+v: want %s started it, %s joined later", roster, a, b)
	}

	// A battle log, started 21:46:03 local.
	dir := t.TempDir()
	if err := os.MkdirAll(filepath.Join(dir, "run", "battle-logs"), 0o755); err != nil {
		t.Fatal(err)
	}
	start := time.Date(2026, 12, 13, 21, 46, 3, 0, time.Local)
	name := "battle-" + start.Format("20060102-150405") + "-port7902.log"
	utc := func(h, m, s int) time.Time { return time.Date(2026, 12, 13, h, m, s, 0, time.Local).UTC() }
	ue := func(t time.Time) string { return t.Format("2006.01.02-15.04.05") }
	log := "21:46:28.059 [" + ue(utc(21, 46, 28)) + ":025][587]LogNet: Login request: /Game/Maps/Launch_P?DNPID=" + a + "?TEAM=1?Name=A userId: X\n" +
		"21:46:30.783 [dn-host-loadout] 21:46:30.782 reputation: controller 00000000149F5B40 (pid " + a + ") player state 0 manager 0 +0x108 0 -> 1\n" +
		"21:49:41.000 [" + ue(utc(21, 49, 41)) + ":000][900]LogNet: Login request: /Game/Maps/Launch_P?DNPID=" + b + "?TEAM=2?Name=B userId: Y\n" +
		"21:50:10.000 took 0.000 s[dn-host-loadout] 21:50:10.274 left: controller 00000000149F5B40 is no longer in the match -- its name/team slot cleared\n" +
		"21:51:00.000 [" + ue(utc(21, 51, 0)) + ":000][950]LogNet: Login request: /Game/Maps/Launch_P?DNPID=" + a + "?TEAM=1?Name=A userId: X\n"
	if err := os.WriteFile(filepath.Join(dir, "run", "battle-logs", name), []byte(log), 0o644); err != nil {
		t.Fatal(err)
	}
	t.Chdir(dir)
	adminBattleLogPresence(name, roster)
	if roster[0].Connected != utc(21, 46, 28).Format(time.RFC3339) || roster[0].Logins != 2 || roster[0].Left != utc(21, 50, 10).Format(time.RFC3339) {
		t.Errorf("A: %+v, want connected 21:46:28, 2 logins, left 21:50:10 (local)", roster[0])
	}
	if roster[1].Connected != utc(21, 49, 41).Format(time.RFC3339) || roster[1].Logins != 1 || roster[1].Left != "" {
		t.Errorf("B: %+v, want connected 21:49:41, 1 login, not left", roster[1])
	}
}
