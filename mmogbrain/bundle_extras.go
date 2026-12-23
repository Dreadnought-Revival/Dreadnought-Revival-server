package main

import (
	"database/sql"
	"strings"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
	"github.com/sirupsen/logrus"
)

// Items added to bundles after players had bought them (marketBundle.extras).
//
// A new purchase grants them like any content. Somebody who already owns what
// the bundle used to hold keeps seeing it as owned, with or without them
// (marketBundleCatalogSeeds). Giving them to earlier buyers is switched off
// until the operator decides.

// grantBundleExtrasToPastBuyers: set to true (and deploy mmogbrain) to give
// every earlier bundle buyer the items added to that bundle. It runs at every
// start and adds only what is missing.
const grantBundleExtrasToPastBuyers = false

// extraItems is the item ids of the bundle's extras.
func (b marketBundle) extraItems() []int32 {
	var out []int32
	for _, v := range dreadconfig.VanityItems() {
		for _, name := range b.extras {
			if v.Name == name {
				out = append(out, v.ItemID)
				break
			}
		}
	}
	return out
}

// bundleMarkers is the core items only this bundle grants: a 'bundle' row for
// one of them proves the bundle was bought (the purchase itself is not
// recorded).
func bundleMarkers(b marketBundle) []int32 {
	shared := map[int32]bool{}
	for _, other := range marketBundles {
		if other.id == b.id {
			continue
		}
		heroes, vanity := other.coreContents()
		for _, id := range append(heroes, vanity...) {
			shared[id] = true
		}
	}
	heroes, vanity := b.coreContents()
	var out []int32
	for _, id := range append(heroes, vanity...) {
		if !shared[id] {
			out = append(out, id)
		}
	}
	return out
}

func grantPastBundleExtrasIfEnabled(database *sql.DB) (players, items int) {
	if !grantBundleExtrasToPastBuyers {
		return 0, 0
	}
	return grantPastBundleExtras(database)
}

// grantPastBundleExtras records each bundle's extras for the players who
// bought it, at price 0 like the bundle's own rows. Safe to repeat: an item
// already recorded is left alone. Returns the players who received something
// and the items recorded.
//
// Not found: a buyer who already owned every marker item when buying (no
// 'bundle' row was written for any of them).
func grantPastBundleExtras(database *sql.DB) (players, items int) {
	if database == nil {
		return 0, 0
	}
	got := map[string]bool{}
	for _, b := range marketBundles {
		extras, markers := b.extraItems(), bundleMarkers(b)
		if len(extras) == 0 || len(markers) == 0 {
			continue
		}
		args := make([]any, len(markers))
		for i, id := range markers {
			args[i] = id
		}
		rows, err := database.Query(`SELECT DISTINCT user_id FROM player_purchases WHERE currency='bundle' AND item_id IN (?`+
			strings.Repeat(",?", len(markers)-1)+`)`, args...)
		if err != nil {
			logrus.WithError(err).Warn("market: bundle buyer scan failed")
			continue
		}
		var buyers []string
		for rows.Next() {
			var pid string
			if rows.Scan(&pid) == nil {
				buyers = append(buyers, pid)
			}
		}
		_ = rows.Close()
		// After Close: one database connection.
		for _, pid := range buyers {
			for _, id := range extras {
				if isFreeVanityItem(id) {
					continue // everybody owns it (the Harvest tint)
				}
				res, err := database.Exec(`INSERT OR IGNORE INTO player_purchases(user_id,item_id,item_type,price_paid,currency) VALUES(?,?,'vanity',0,'bundle')`, pid, id)
				if err != nil {
					logrus.WithError(err).WithFields(logrus.Fields{"player": pid, "item": id}).Warn("market: bundle extra not granted")
					continue
				}
				if n, _ := res.RowsAffected(); n == 1 {
					items++
					got[pid] = true
				}
			}
		}
	}
	return len(got), items
}
