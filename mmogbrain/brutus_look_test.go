package main

import (
	"strconv"
	"strings"
	"testing"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
)

// Brutus has no precast blueprint in this client, so it wore its line's
// default (Vindicta's tier IV parts) and nobody owned its own four parts
// (player report 2026-12-12). Its look comes from the game's own data now
// (dreadconfig.missingBlueprintAppearances): an owner is sent its parts as
// owned, in the Assault Light form the customizer checks, and an
// uncustomised Brutus wears them -- in the order the game's "Modified
// Brutus" lists them.
func TestBrutusWearsAndOwnsItsOwnParts(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "00000000000000000000000000000004"
	setCredits(t, pid, 0)
	const brutus = 33489299
	tx, err := database.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err := grantUnlockedShipLoadout(tx, pid, brutus); err != nil {
		t.Fatal(err)
	}
	if err := tx.Commit(); err != nil {
		t.Fatal(err)
	}

	parts := []int32{352256227, 352256229, 352256228, 352256230} // Forecastle, Hull, Bridge, Stern
	want := "335872227#335872229#335872228#335872230"            // as "Modified Brutus" wears them
	got := make([]string, 0, len(parts))
	for _, id := range parts {
		got = append(got, strconv.Itoa(int(shipVanityClientID(id, eyShipClassByKey["AssaultLight"]))))
	}
	if strings.Join(got, "#") != want {
		t.Fatalf("Assault Light forms %s, want %s (the class byte)", strings.Join(got, "#"), want)
	}

	items := string(buildMmogPlayerGetPayload(pid))
	for _, id := range parts {
		v, _ := dreadconfig.VanityItemByID(id)
		if !strings.Contains(v.Name, "_Minotaurus_") {
			t.Fatalf("%d is %s, not a Brutus part", id, v.Name)
		}
		for _, form := range []int32{id, shipVanityClientID(id, eyShipClassByKey["AssaultLight"])} {
			if countWireStringField(items, "ItemID", strconv.Itoa(int(form))) != 1 {
				t.Errorf("Brutus owner does not own %s (%d)", v.Name, form)
			}
		}
	}

	info, ok := dreadconfig.ShipBlueprintDisplayInfo(brutus, "AssaultLight", "Oberon")
	if !ok || !strings.HasPrefix(info, "352256227#352256229#352256228#352256230;") {
		t.Errorf("uncustomised Brutus look %q, want its own four parts", info)
	}
}
