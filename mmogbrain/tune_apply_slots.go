package main

import (
	"encoding/json"
	"net/http"
	"slices"
	"strings"
	"sync"
)

// Which tune slots the apply reply carries (Balancing page, "Apply mode
// sends"). A slot left out is not in the reply at all, so the client's
// YTuneManager::Set fills it with the empty node a missing field gives --
// the state an apply account played in before 2026-12-13, when the reply
// carried nothing usable.
//
// Why (2026-12-13): with every slot filled, an apply account's client loads
// the match map and then never completes loading: no
// "UYPlayerOrbitComponent::StartOrbitTransition", no ServerReadyForJoining,
// no ship; the player sits under the map (operator test, two matches). One
// of the slots stops a loading step; leaving them out one group at a time
// finds which. Battle servers are not affected (they apply the published
// version from their own tables, battle_tune.go).
//
// Stored in server_flags tune_apply_slots (comma list); no row = every slot.
var tuneApplySlotNames = []string{"WeaponsTune", "ProjectilesTune", "OfficersTune", "GameModifiersTune",
	"BattleReadyTune", "AbilitiesTune", "FeatsTune"}

var tuneApplySlots struct {
	once sync.Once
	mu   sync.RWMutex
	on   map[string]bool // nil = every slot
}

func loadTuneApplySlots() {
	tuneApplySlots.once.Do(func() {
		var v string
		if database := currentMmogPlayerStateDB(); database != nil {
			_ = database.QueryRow(`SELECT value FROM server_flags WHERE name='tune_apply_slots'`).Scan(&v)
		}
		setTuneApplySlots(v, v != "")
	})
}

func setTuneApplySlots(list string, stored bool) {
	var on map[string]bool
	if stored {
		on = map[string]bool{}
		for _, s := range strings.Split(list, ",") {
			if s = strings.TrimSpace(s); slices.Contains(tuneApplySlotNames, s) {
				on[s] = true
			}
		}
	}
	tuneApplySlots.mu.Lock()
	tuneApplySlots.on = on
	tuneApplySlots.mu.Unlock()
}

// tuneApplySlotSent reports whether the apply reply carries a slot. Slots
// that are not in the list (HavocTune) are never sent anyway.
func tuneApplySlotSent(slot string) bool {
	loadTuneApplySlots()
	tuneApplySlots.mu.RLock()
	defer tuneApplySlots.mu.RUnlock()
	return tuneApplySlots.on == nil || tuneApplySlots.on[slot]
}

// tuneApplySlotsSent lists the slots the apply reply carries, for the page.
func tuneApplySlotsSent() []string {
	out := []string{}
	for _, s := range tuneApplySlotNames {
		if tuneApplySlotSent(s) {
			out = append(out, s)
		}
	}
	return out
}

func adminAPITuneApplySlots(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Slots []string `json:"slots"`
	}
	if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, 2048)).Decode(&req); err != nil || req.Slots == nil {
		writeAdminError(w, http.StatusBadRequest, `send {"slots": ["WeaponsTune", ...]}`)
		return
	}
	for _, s := range req.Slots {
		if !slices.Contains(tuneApplySlotNames, s) {
			writeAdminError(w, http.StatusBadRequest, s+" is not a tune slot")
			return
		}
	}
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	before := tuneApplySlotsSent()
	list := strings.Join(req.Slots, ",")
	if _, err := database.Exec(`INSERT OR REPLACE INTO server_flags(name,value) VALUES('tune_apply_slots',?)`, list); err != nil {
		writeAdminError(w, http.StatusInternalServerError, "could not save")
		return
	}
	loadTuneApplySlots()
	setTuneApplySlots(list, true)
	adminAudit(database, r, "tune apply slots", "", map[string]any{"from": before, "to": tuneApplySlotsSent()})
	adminAPITune(w, r)
}
