package main

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
)

func contractTiles(catalog string) []map[string]any {
	key := "entities"
	if catalog == "bundles" {
		key = "Bundles"
	}
	var out []map[string]any
	for _, e := range gatewayBootstrapPayload("", catalog, true)[key].([]any) {
		if entity := e.(map[string]any); fmt.Sprint(entity["entity_id"]) == fmt.Sprint(contractTileID) {
			out = append(out, entity)
		}
	}
	return out
}

// The GP PACKS tab lists offers of the virtual currency catalog whose credits
// price is not 0 and shows no price below 1; the amount comes from /bundles.
func TestContractTileInTheGPPacksTab(t *testing.T) {
	useTempMmogPlayerStateDB(t)
	before := contractGPReward()
	t.Cleanup(func() { _ = setContractGPReward(nil, before) })
	for gp, name := range map[int32]string{1000: "Contracts give 1K GP each", 200: "Contracts give 200 GP each", 1500: "Contracts give 1,500 GP each"} {
		_ = setContractGPReward(nil, gp)
		tiles, index := contractTiles("currency_catalog_virtual"), contractTiles("bundles")
		if len(tiles) != 1 || len(index) != 1 {
			t.Fatalf("%d GP: %d tiles, %d index entries, want 1 and 1", gp, len(tiles), len(index))
		}
		e := tiles[0]
		if fmt.Sprint(e["CRPrice"]) != "-1" || fmt.Sprint(e["SPPrice"]) != "0" || e["currency_id"] != "CR" {
			t.Errorf("price CR %v SP %v (%v), want -1 / 0 / CR", e["CRPrice"], e["SPPrice"], e["currency_id"])
		}
		prices, _ := e["prices"].([]any)
		if len(prices) != 1 || prices[0].(map[string]any)["amount"] != "-1" {
			t.Errorf("prices %v, want one of -1", e["prices"])
		}
		if got := e["name"].(dreadconfig.Localized)["en"]; got != name {
			t.Errorf("name %q, want %q", got, name)
		}
		if index[0]["external_id"] != e["entity_id"] {
			t.Errorf("index id %v, tile id %v", index[0]["external_id"], e["entity_id"])
		}
		if got := index[0]["currency"].([]any)[0].(map[string]any)["amount"]; got != gp {
			t.Errorf("amount %v, want %d", got, gp)
		}
	}
	_ = setContractGPReward(nil, 0)
	if n := len(contractTiles("currency_catalog_virtual")); n != 0 {
		t.Errorf("contracts pay nothing, but %d tiles", n)
	}
	if _, err := os.Stat(filepath.Join(dreadconfig.MarketImagesDir(), contractTileImage)); err != nil {
		t.Errorf("picture file: %v", err)
	}
}

// "GET GP" in the tile's popup is refused: nothing is charged, paid or owned.
func TestContractTileCannotBeBought(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	mmogPlayerStateForPID(auditPID)
	if _, err := database.Exec(`UPDATE player_state SET soft_currency=5000, premium_currency=70 WHERE user_id=?`, auditPID); err != nil {
		t.Fatal(err)
	}
	for _, offer := range []string{"970010", "999970010"} {
		reply := buildMmogPurchasePayload("YA_PurchaseItem", auditPID, auditRequest("YA_PurchaseItem", "offer", offer, "quantity", "1"))
		if got := protocol.ExtractStringField(reply, "result"); got != "failed" {
			t.Errorf("offer %s: %q, want failed", offer, got)
		}
	}
	var credits, gp int64
	_ = database.QueryRow(`SELECT soft_currency, premium_currency FROM player_state WHERE user_id=?`, auditPID).Scan(&credits, &gp)
	if credits != 5000 || gp != 70 || auditPurchaseRows(t, auditPID, contractTileID) != 0 {
		t.Errorf("after two refusals: %d credits, %d GP, want 5000 / 70 and no purchase row", credits, gp)
	}
}
