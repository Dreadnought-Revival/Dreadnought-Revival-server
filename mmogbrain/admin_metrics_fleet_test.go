package main

import (
	"testing"
	"time"
)

// Highest fleet unlocked per account (the server's rule: tier II-III ship ->
// Veteran, tier IV-V -> Legendary) and players per fleet played.
func TestAdminMetricsFleets(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	now := time.Date(2026, 12, 13, 12, 0, 0, 0, time.UTC)
	for _, q := range []string{
		`INSERT INTO player_state(user_id,display_name,updated_at) VALUES
			('p1','A','2026-12-13 10:00:00'),('p2','B','2026-12-13 10:00:00'),('p3','C','2026-11-01 10:00:00'),('p4','D','2026-12-13 10:00:00')`,
		// Agosta T1, Dola T3, Gora T5 (base_ship_loadouts_gen.go)
		`INSERT INTO player_ship_loadouts(user_id,loadout_id,native_loadout_id,precast_loadout_id,ship_id,loadout_name) VALUES
			('p1',33489262,'n',33489262,1,'x'),('p2',33489262,'n',33489262,1,'x'),('p2',33489271,'n',33489271,1,'x'),('p3',33489298,'n',33489298,1,'x')`,
		`INSERT INTO battle_results(match_id,user_id,outcome,fleet_type,created_at) VALUES
			('a','p1','win',1,'2026-12-13 09:00:00'),('b','p2','win',2,'2026-12-13 09:00:00'),('c','p2','loss',2,'2026-12-13 10:00:00'),
			('d','p2','win',1,'2026-12-13 11:00:00')`,
	} {
		if _, err := database.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	m := adminCollectMetrics(database, 1, now)
	reached := m["fleet_reached"].(map[string]map[string]int)
	if all := reached["all"]; all["Recruit"] != 2 || all["Veteran"] != 1 || all["Legendary"] != 1 {
		t.Errorf("all accounts: %v, want Recruit 2 (p1, p4 without ships), Veteran 1, Legendary 1", all)
	}
	if act := reached["active"]; act["Recruit"] != 2 || act["Veteran"] != 1 || act["Legendary"] != 0 {
		t.Errorf("active: %v, want p3 (Legendary) not active", act)
	}
	if fp := m["fleet_players"].(map[string]int); fp["Recruit"] != 2 || fp["Veteran"] != 1 {
		t.Errorf("players per fleet: %v, want Recruit 2, Veteran 1 (distinct)", fp)
	}
}
