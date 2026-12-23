package main

import (
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
)

// The client's CREDIT PACKS tile (issue #21): it takes the ids of the virtual
// currency catalog, finds the /bundles entry whose external_id is that id and
// shows currency[0].amount; its picture is a URL, and with none the loading
// dots never stop.
func TestCreditPackTilesHaveAmountAndPicture(t *testing.T) {
	t.Setenv("PUBLIC_HOST", "")
	req := httptest.NewRequest("GET", "https://example.test:1234/api/v1/bundles", nil)
	catalog := gatewayAbsoluteImageURLs(gatewayBootstrapPayload("", "currency_catalog_virtual", false), req)
	index := map[string]map[string]any{}
	for _, e := range gatewayAbsoluteImageURLs(gatewayBootstrapPayload("", "bundles", false), req)["Bundles"].([]any) {
		entity := e.(map[string]any)
		index[entity["external_id"].(string)] = entity
	}
	seen := 0
	for _, e := range catalog["entities"].([]any) {
		entity := e.(map[string]any)
		pack, ok := creditPackByID(entity["ID"].(int32))
		if !ok {
			continue
		}
		seen++
		raw := index[entity["entity_id"].(string)]
		if raw == nil {
			t.Fatalf("pack %d: no /bundles entry with external_id %v", pack.id, entity["entity_id"])
		}
		if got := raw["currency"].([]any)[0].(map[string]any)["amount"]; got != pack.credits() {
			t.Errorf("pack %d: amount %v, want %d", pack.id, got, pack.credits())
		}
		if got, want := entity["full_image_url"], "https://example.test:1234/market-images/"+creditPackImage; got != want {
			t.Errorf("pack %d: picture %v, want %q", pack.id, got, want)
		}
	}
	if seen != len(creditPacks) {
		t.Errorf("%d packs in the currency catalog, want %d", seen, len(creditPacks))
	}
	if _, err := os.Stat(filepath.Join(dreadconfig.MarketImagesDir(), creditPackImage)); err != nil {
		t.Errorf("picture file: %v", err)
	}
}

// Every hero offer has a picture: a tile without one shows loading dots for
// ever. The Jerina's blueprint names no icon (issue #8).
func TestEveryHeroOfferHasAPicture(t *testing.T) {
	for _, seed := range heroCatalogSeeds("") {
		if seed.image == "" {
			t.Errorf("hero %d (%s): no picture", seed.itemID, seed.displayName)
			continue
		}
		if _, err := os.Stat(filepath.Join(dreadconfig.MarketImagesDir(), seed.image)); err != nil {
			t.Errorf("hero %d (%s): %v", seed.itemID, seed.displayName, err)
		}
	}
}
