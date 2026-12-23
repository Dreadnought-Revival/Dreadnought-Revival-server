package main

import (
	"database/sql"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/sirupsen/logrus"
)

// Buy-and-equip on the captain screen: the client saves the look WITH the new
// item (YA_SavePlayerDisplayInformation) just BEFORE it buys it
// (YA_PurchaseItem). The save finds the item unowned and puts the old one back
// (ownedCaptainDisplayInfo), so a bought outfit was not worn. All 8 "captain:
// unowned item" warnings of 2026-12-22 were followed within the same second by
// the purchase of exactly that item.
//
// The refused slots are remembered for a short time and put on when the
// purchase of that item succeeds. The ownership check is unchanged: nothing is
// stored before the item is owned.

// pendingCaptainLookTTL is how long a refused slot waits for its purchase.
// GUESS: the observed gap is under a second; a minute covers a slow link
// without putting an outfit on somebody who buys it much later.
const pendingCaptainLookTTL = time.Minute

type pendingCaptainLook struct {
	gender string
	slots  map[string]int32 // slot key ("iiS") -> the refused item
	at     time.Time
}

var (
	pendingCaptainLooksMu sync.Mutex
	pendingCaptainLooks   = map[string]pendingCaptainLook{}
	pendingCaptainClock   = time.Now // replaced in tests
)

// rememberRefusedCaptainLook records the slots of a save that did not survive
// the ownership check: requested is what the client sent, stored what was
// kept. The last save decides, so one without a refusal forgets the earlier.
func rememberRefusedCaptainLook(playerPID, requested, stored string) {
	gender, fields := captainSlots(requested)
	_, kept := captainSlots(stored)
	slots := map[string]int32{}
	for key, value := range fields {
		if !strings.HasPrefix(key, "ii") || kept[key] == value {
			continue
		}
		if id, err := strconv.ParseInt(value, 10, 32); err == nil && id > 0 {
			slots[key] = int32(id)
		}
	}
	pendingCaptainLooksMu.Lock()
	defer pendingCaptainLooksMu.Unlock()
	now := pendingCaptainClock()
	for pid, p := range pendingCaptainLooks {
		if now.Sub(p.at) > pendingCaptainLookTTL {
			delete(pendingCaptainLooks, pid)
		}
	}
	if len(slots) == 0 {
		delete(pendingCaptainLooks, playerPID)
		return
	}
	pendingCaptainLooks[playerPID] = pendingCaptainLook{gender: gender, slots: slots, at: now}
}

func captainSlots(displayInfo string) (string, map[string]string) {
	gender, rest, _ := strings.Cut(displayInfo, ";")
	out := map[string]string{}
	for _, field := range strings.Split(rest, "#") {
		if key, value, ok := strings.Cut(field, "="); ok {
			out[key] = strings.TrimSpace(value)
		}
	}
	return gender, out
}

// takePendingCaptainSlots removes and returns the slots waiting for itemID.
func takePendingCaptainSlots(playerPID string, itemID int32) (gender string, keys map[string]bool) {
	pendingCaptainLooksMu.Lock()
	defer pendingCaptainLooksMu.Unlock()
	p, ok := pendingCaptainLooks[playerPID]
	if !ok || pendingCaptainClock().Sub(p.at) > pendingCaptainLookTTL {
		return "", nil
	}
	keys = map[string]bool{}
	for key, id := range p.slots {
		if id == itemID {
			keys[key] = true
			delete(p.slots, key)
		}
	}
	if len(p.slots) == 0 {
		delete(pendingCaptainLooks, playerPID)
	}
	return p.gender, keys
}

// applyPendingCaptainLook puts a just-bought item into the slots a refused
// save asked for, and reports whether the stored look changed. The other
// slots stay as stored.
func applyPendingCaptainLook(database *sql.DB, playerPID string, itemID int32) bool {
	gender, keys := takePendingCaptainSlots(playerPID, itemID)
	if len(keys) == 0 {
		return false
	}
	var stored string
	if err := database.QueryRow(`SELECT display_info FROM player_state WHERE user_id=?`, playerPID).Scan(&stored); err != nil {
		return false
	}
	storedGender, rest, ok := strings.Cut(stored, ";")
	if !ok || storedGender != gender {
		return false
	}
	fields := strings.Split(rest, "#")
	changed := false
	for i, field := range fields {
		key, _, ok := strings.Cut(field, "=")
		if ok && keys[key] {
			fields[i] = key + "=" + strconv.Itoa(int(itemID))
			changed = true
		}
	}
	if !changed {
		return false
	}
	// Through the same ownership check as any save.
	look := ownedCaptainDisplayInfo(playerPID, stored, storedGender+";"+strings.Join(fields, "#"))
	if look == stored {
		return false
	}
	if _, err := database.Exec(`UPDATE player_state SET display_info=?, updated_at=datetime('now') WHERE user_id=?`, look, playerPID); err != nil {
		logrus.WithError(err).WithField("player", playerPID).Warn("captain: could not put the bought item on")
		return false
	}
	logrus.WithFields(logrus.Fields{"player": playerPID, "item": itemID}).Info("captain: put the bought item on")
	return true
}
