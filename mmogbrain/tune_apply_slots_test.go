package main

import (
	"sync"
	"testing"
)

// A slot switched off on the Balancing page is not in the apply reply; the
// others are. No setting stored = every slot.
func TestTuneApplySlotsLeaveOut(t *testing.T) {
	useTempMmogPlayerStateDB(t)
	reset := func() { tuneApplySlots.once = sync.Once{}; tuneApplySlots.on = nil }
	reset()
	t.Cleanup(reset)

	ret := tuneDocumentOf(t, func() []byte { t.Setenv("DN_TUNE_SEND", "1"); return buildMmogTunePayload() }())
	for _, slot := range tuneApplySlotNames {
		if ret.child(slot) == nil {
			t.Errorf("nothing stored: %s missing", slot)
		}
	}

	tuneApplySlots.once.Do(func() {})
	setTuneApplySlots("WeaponsTune,ProjectilesTune,OfficersTune,bogus", true)
	ret = tuneDocumentOf(t, buildMmogTunePayload())
	for _, slot := range []string{"WeaponsTune", "ProjectilesTune", "OfficersTune"} {
		if ret.child(slot) == nil {
			t.Errorf("%s switched on but missing", slot)
		}
	}
	for _, slot := range []string{"GameModifiersTune", "BattleReadyTune", "AbilitiesTune", "FeatsTune"} {
		if ret.child(slot) != nil {
			t.Errorf("%s switched off but sent", slot)
		}
	}
	if ret.child("MetaData") == nil || ret.child("MetaData").child("Version") == nil {
		t.Error("MetaData.Version missing with slots left out")
	}
	if got := tuneApplySlotsSent(); len(got) != 3 {
		t.Errorf("slots sent %v, want the 3 switched on (bogus ignored)", got)
	}
}
