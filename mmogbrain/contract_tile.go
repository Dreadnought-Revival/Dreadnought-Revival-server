package main

import (
	"strconv"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
)

// The Market's GP PACKS tab (operator's wish, 2026-12-23): one tile that is
// not for sale and says that contracts pay GP. The original sold GP for real
// money there; this server sells none, so the tab was empty.
//
// How the client lists it (0x140AB2C50, called with 1 for this tab by
// 0x140AEC440): the same id list as the CREDIT PACKS tab (credit_packs.go),
// but an offer counts when its CREDITS price (+0x34) is not 0. UI_Market_Item
// shows a price only when it is greater than 0 and hides the price field
// otherwise, and the offer loader (0x142A6D760) reads the number signed. So a
// price of -1 is listed without a price.
//
// A click still opens the tab's own popup (UI_Popup_CreditsToGPDetails: credits
// cost -1, the GP amount, a "GET GP" button); there is no field that stops it.
// Its button sends an ordinary purchase, which is refused (contractTileID in
// buildMmogPurchaseItemPayload), so nothing is ever charged or paid.
const contractTileID int32 = 970010 // free: the original packs end at 970009

const contractTileImage = "UI_Generic_Icon_GP_Large.png"

func isContractTile(id int32) bool { return id == contractTileID || id == 999000000+contractTileID }

// contractTileName is short because the tile's name field has no line wrap.
func contractTileName(gp int32) string {
	amount := formatThousands(gp)
	if gp%1000 == 0 {
		amount = formatThousands(gp/1000) + "K"
	}
	return "Contracts give " + amount + " GP each"
}

// contractTileEntities is the tile for the virtual currency catalog, with the
// reward set on the dashboard; none when contracts pay no GP.
func contractTileEntities(playerDataReady bool) []any {
	gp := contractGPReward()
	if gp <= 0 {
		return nil
	}
	name := contractTileName(gp)
	text := "Every completed daily contract gives " + formatThousands(gp) + " GP when you claim it."
	entity := gatewayMarketEntity(gatewayCatalogEntitySeed{
		itemID:               contractTileID,
		externalID:           "999" + strconv.Itoa(int(contractTileID)),
		displayName:          name,
		description:          text,
		entityType:           "item",
		itemType:             "currency_pack",
		priceCurrencyID:      "CR",
		priceAmount:          -1,
		quantity:             1,
		localizedName:        dreadconfig.Localized{"en": name},
		localizedDescription: dreadconfig.Localized{"en": text},
		image:                contractTileImage,
	}, playerDataReady)
	entity["currency"] = []any{map[string]any{"amount": gp, "currency_type": "SP"}}
	return []any{entity}
}

// contractTileIndex is its /bundles entry, where the client reads the amount
// (creditPackIndex).
func contractTileIndex(playerDataReady bool) []any {
	out := contractTileEntities(playerDataReady)
	for _, e := range out {
		entity := e.(map[string]any)
		entity["external_id"] = entity["entity_id"]
	}
	return out
}
