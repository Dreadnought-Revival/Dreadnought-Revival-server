package main

import (
	"database/sql"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
)

const cosmeticsTestPID = "11111111111111111111111111111111"

func cosmeticsTestPlayer(t *testing.T) *sql.DB {
	t.Helper()
	database := useTempMmogPlayerStateDB(t)
	if err := seedMmogPlayerState(database, cosmeticsTestPID); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`UPDATE player_state SET premium_currency=100000 WHERE user_id=?`, cosmeticsTestPID); err != nil {
		t.Fatal(err)
	}
	return database
}

func buyForTest(t *testing.T, id int32) string {
	t.Helper()
	req := protocol.AppendStringField(nil, "RT", "YA_PurchaseItem")
	req = append(req, protocol.AppendStringField(nil, "offer", "999"+strconv.Itoa(int(id)))...)
	return protocol.ExtractStringField(buildMmogPurchasePayload("YA_PurchaseItem", cosmeticsTestPID, protocol.AppendRootEnd(req)), "result")
}

func TestWithdrawnCosmeticsAreOfferedToOwnersOnly(t *testing.T) {
	database := cosmeticsTestPlayer(t)
	const akkoro, dreadH int32 = 352256379, 352256404
	offered := func(owned map[int32]struct{}, id int32) (found, asOwned bool) {
		for _, seed := range vanityCatalogSeeds(owned, nil) {
			if sharedGearID(seed.itemID) == id {
				return true, seed.owned
			}
		}
		return false, false
	}
	for _, id := range []int32{akkoro, dreadH, 352256444, 385810662, 419365129} {
		if found, _ := offered(nil, id); found {
			t.Errorf("%d offered to a player without it", id)
		}
		if got := buyForTest(t, id); got == "bought" {
			t.Errorf("%d sold", id)
		}
		if found, asOwned := offered(map[int32]struct{}{id: {}}, id); !found || !asOwned {
			t.Errorf("%d: owner's offer found=%v owned=%v", id, found, asOwned)
		}
	}
	// An owner is refunded, once, and keeps it and can fit it.
	if _, err := database.Exec(`INSERT INTO player_purchases(user_id,item_id,item_type,price_paid,currency) VALUES(?,?,'vanity',100,'SP_regular')`, cosmeticsTestPID, akkoro); err != nil {
		t.Fatal(err)
	}
	before := premium(t, cosmeticsTestPID)
	if n := refundFreeCosmeticPurchases(database); n != 1 || premium(t, cosmeticsTestPID) != before+100 {
		t.Errorf("%d refunded, GP %d -> %d", n, before, premium(t, cosmeticsTestPID))
	}
	if n := refundFreeCosmeticPurchases(database); n != 0 {
		t.Errorf("%d refunded twice", n)
	}
	if !ownedItemSet(cosmeticsTestPID)[akkoro] {
		t.Error("owner lost the withdrawn part")
	}
}

func TestBoughtCaptainItemIsPutOn(t *testing.T) {
	const suit int32 = 872349895  // Neptune Hunter (M)
	const other int32 = 872349910 // Jovian Social Uniform (M)
	look := func(s int32) string {
		return "GENDER_MALE;#iiS=" + strconv.Itoa(int(s)) + "#iiH=" + captainSlotDefaults["GENDER_MALE"]["iiH"] + "#bIam=0"
	}
	start := look(872349706) // Standard Issue
	now := time.Unix(1_800_000_000, 0)
	pendingCaptainClock = func() time.Time { return now }
	defer func() { pendingCaptainClock = time.Now }()

	var database *sql.DB
	reset := func() {
		database = cosmeticsTestPlayer(t)
		pendingCaptainLooks = map[string]pendingCaptainLook{}
		if _, err := database.Exec(`UPDATE player_state SET display_info=? WHERE user_id=?`, start, cosmeticsTestPID); err != nil {
			t.Fatal(err)
		}
	}
	save := func(s string) {
		req := protocol.AppendStringField(nil, "disp", s)
		if err := persistSavePlayerDisplayInformation(database, cosmeticsTestPID, protocol.AppendRootEnd(req)); err != nil {
			t.Fatal(err)
		}
	}
	worn := func() string {
		var s string
		if err := database.QueryRow(`SELECT display_info FROM player_state WHERE user_id=?`, cosmeticsTestPID).Scan(&s); err != nil {
			t.Fatal(err)
		}
		_, v := captainSlots(s)
		return v["iiS"]
	}
	want := func(step string, id int32) {
		t.Helper()
		if got := worn(); got != strconv.Itoa(int(id)) {
			t.Errorf("%s: wearing %s, want %d", step, got, id)
		}
	}

	// Save, then purchase (what the client does).
	reset()
	save(look(suit))
	want("before buying", 872349706)
	if got := buyForTest(t, suit); got != "bought" {
		t.Fatalf("purchase %q", got)
	}
	want("save then buy", suit)

	// Purchase, then save.
	reset()
	buyForTest(t, suit)
	save(look(suit))
	want("buy then save", suit)

	// A failed purchase puts nothing on; a retry that succeeds does.
	reset()
	if _, err := database.Exec(`UPDATE player_state SET premium_currency=0 WHERE user_id=?`, cosmeticsTestPID); err != nil {
		t.Fatal(err)
	}
	save(look(suit))
	if got := buyForTest(t, suit); got == "bought" {
		t.Fatal("bought without GP")
	}
	want("failed purchase", 872349706)

	// Another item's purchase puts nothing on.
	reset()
	save(look(suit))
	buyForTest(t, other)
	want("other item bought", 872349706)

	// Expired.
	reset()
	save(look(suit))
	now = now.Add(pendingCaptainLookTTL + time.Second)
	buyForTest(t, suit)
	want("expired", 872349706)

	// A later save wins.
	reset()
	save(look(suit))
	save(start)
	buyForTest(t, suit)
	want("later save", 872349706)
}

func TestBundleExtrasAndPastBuyers(t *testing.T) {
	database := cosmeticsTestPlayer(t)
	want := map[int]int{1: 1, 2: 2, 3: 9, 4: 2, 5: 3, 6: 2}
	for _, b := range marketBundles {
		n := int(b.id - marketBundleIDBase)
		if got := len(b.extraItems()); got != want[n] || got != len(b.extras) {
			t.Errorf("%s: %d extras resolve, want %d of %d", b.name, got, want[n], len(b.extras))
		}
		// Everything a bundle grants can be used: no captain item outside the
		// templates.
		for _, id := range b.extraItems() {
			if isUnwearableCaptainItem(id) {
				t.Errorf("%s: unwearable extra %d", b.name, id)
			}
		}
		if len(b.extras) > 0 && len(bundleMarkers(b)) == 0 {
			t.Errorf("%s: buyers cannot be told apart", b.name)
		}
	}

	rogue, _ := marketBundleByID(marketBundleIDBase + 1)
	seed := func() gatewayCatalogEntitySeed {
		for _, s := range marketBundleCatalogSeeds(cosmeticsTestPID) {
			if s.itemID == rogue.id {
				return s
			}
		}
		t.Fatal("no Rogue Cache")
		return gatewayCatalogEntitySeed{}
	}
	all := len(seed().offerItemIDs)
	// An earlier buyer: the old contents, as bundle rows.
	heroes, vanity := rogue.coreContents()
	for _, id := range append(heroes, vanity...) {
		if _, err := database.Exec(`INSERT INTO player_purchases(user_id,item_id,item_type,price_paid,currency) VALUES(?,?,'vanity',0,'bundle')`, cosmeticsTestPID, id); err != nil {
			t.Fatal(err)
		}
	}
	if s := seed(); !s.owned || len(s.offerItemIDs) != all-1 {
		t.Errorf("earlier buyer: owned=%v items=%d, want owned with %d", s.owned, len(s.offerItemIDs), all-1)
	}
	if p, n := grantPastBundleExtras(database); p != 1 || n != 1 {
		t.Errorf("granted %d items to %d players, want 1 to 1", n, p)
	}
	if p, n := grantPastBundleExtras(database); p != 0 || n != 0 {
		t.Errorf("second run granted %d to %d", n, p)
	}
	if s := seed(); !s.owned || len(s.offerItemIDs) != all {
		t.Errorf("after the grant: owned=%v items=%d, want %d", s.owned, len(s.offerItemIDs), all)
	}
	v, _ := dreadconfig.VanityItemByID(rogue.extraItems()[0])
	if !strings.Contains(v.Name, "Mechanic01") || !ownedItemSet(cosmeticsTestPID)[v.ItemID] {
		t.Errorf("extra %s not owned", v.Name)
	}
}
