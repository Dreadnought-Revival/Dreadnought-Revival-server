package main

import (
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/sirupsen/logrus/hooks/test"
)

// A client whose replies arrive late asks to spend ship XP an earlier research
// already spent. The refusal charges nothing, and it is logged: without a line
// the player's "failed" could not be explained from the server's side.
func TestUnlockItemShortOfXPIsRefusedAndLogged(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "650dd79476a1484b8adcd01ac2f17354"
	const module = int32(67829977) // a per-ship module in the tech tree
	if err := seedMmogPlayerState(database, pid); err != nil {
		t.Fatalf("seed: %v", err)
	}
	cost, inTree := techTreeResearchCost(module)
	if _, _, known := researchShip(module); !inTree || !known || cost < 1000 {
		t.Fatalf("fixture: module %d cost=%d inTree=%v knownShip=%v", module, cost, inTree, known)
	}
	if _, err := database.Exec(`UPDATE player_state SET free_xp=? WHERE user_id=?`, cost, pid); err != nil {
		t.Fatalf("fund: %v", err)
	}
	// The module's hull, researched before it.
	if hull, missing := missingHullPrerequisite(pid, module); missing {
		if _, err := database.Exec(`INSERT INTO player_purchases(user_id,item_id,item_type,price_paid,currency)
			VALUES(?,?,'loadout',0,'freexp')`, pid, hull); err != nil {
			t.Fatalf("grant the hull: %v", err)
		}
	}
	hook := test.NewGlobal()
	t.Cleanup(hook.Reset)

	request := func(shipXP, freeXP int32) []byte {
		var b []byte
		b = protocol.AppendStringField(b, "RT", "YA_UnlockItem")
		b = protocol.AppendInt32Field(b, "ItemID", module)
		b = protocol.AppendInt32Field(b, "ShipXp", shipXP)
		return protocol.AppendInt32Field(b, "FreeXp", freeXP)
	}
	refused := func(shipXP, freeXP int32, message string) {
		t.Helper()
		hook.Reset()
		if err := persistUnlockItem(database, pid, request(shipXP, freeXP)); err != nil {
			t.Fatalf("unlock: %v", err)
		}
		if outcome, ok := takeUnlockOutcome(pid, module); !ok || outcome.succeeded {
			t.Fatalf("outcome = %+v (recorded %v), want a refusal", outcome, ok)
		}
		var owned, freeLeft int32
		if err := database.QueryRow(`SELECT COUNT(*) FROM player_purchases WHERE user_id=? AND item_id=?`, pid, module).Scan(&owned); err != nil {
			t.Fatalf("count: %v", err)
		}
		if err := database.QueryRow(`SELECT free_xp FROM player_state WHERE user_id=?`, pid).Scan(&freeLeft); err != nil {
			t.Fatalf("free xp: %v", err)
		}
		if owned != 0 || freeLeft != cost {
			t.Fatalf("owned=%d free_xp=%d, want 0 and %d untouched", owned, freeLeft, cost)
		}
		for _, entry := range hook.AllEntries() {
			if entry.Message == message {
				return
			}
		}
		t.Fatalf("no log line %q", message)
	}

	// The ship has no XP at all.
	refused(500, cost-500, "mmog: YA_UnlockItem refused -- not enough ship XP")
	// More free XP offered than the account has.
	refused(0, cost+1, "mmog: YA_UnlockItem refused -- not enough free XP")
}
