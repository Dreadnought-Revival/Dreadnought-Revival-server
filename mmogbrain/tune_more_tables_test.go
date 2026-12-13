package main

import (
	"encoding/json"
	"strings"
	"testing"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
)

// Since 2026-12-13 every table the client's tune manager loads is editable:
// each ability table and each ship-feat table on its own, plus game
// modifiers and battle-ready rules. A battle server gets each change under
// the data table it exports (the mod patches that table's JSON), and an
// apply account gets it inside the AbilitiesTune / FeatsTune slot.
func TestAbilityAndFeatTablesAreEditable(t *testing.T) {
	useTempMmogPlayerStateDB(t)
	useCleanTuneEditor(t)
	tuneBattleServers.loaded.Store(true)
	tuneBattleServers.off.Store(false)
	t.Cleanup(func() { tuneBattleServers.loaded.Store(false); tuneBattleServers.off.Store(false) })

	const pulse = "AbilitiesTune.DN_AbilityPulse_OTS_DT"
	const feats = "FeatsTune.DN_Feats_AssaultHeavy"
	changes := []tuneChange{
		{Table: pulse, Row: "AB_AS_Per_Pls_EnDec_BP", Field: "m_coolDown", Value: json.Number("25.0")},
		{Table: feats, Row: "EnergyOnThrust", Field: "m_enabling", Value: "OnAcquire()"},
		{Table: "GameModifiersTune", Row: "YGMT_TURBO_TDM", Field: "m_feats", Value: "ModifierSpeed;ModifierDamage"},
		{Table: "BattleReadyTune", Row: "defaultRecruit", Field: "m_minConectedTime", Value: json.Number("10.0")},
	}
	for _, c := range changes {
		if why := checkTuneChange(c); why != "" {
			t.Fatalf("%s.%s.%s refused: %s", c.Table, c.Row, c.Field, why)
		}
	}
	// The abilities' copy of the projectile table is edited as Projectiles.
	if checkTuneChange(tuneChange{Table: "AbilitiesTune.DN_Projectile_OTS_DT", Row: "x", Field: "m_abilityDamage", Value: json.Number("1")}) == "" {
		t.Error("AbilitiesTune.DN_Projectile_OTS_DT is editable on its own")
	}
	// Lists (m_cooldownWin) are not plain values.
	if checkTuneChange(tuneChange{Table: "BattleReadyTune", Row: "defaultRecruit", Field: "m_cooldownWin", Value: json.Number("1")}) == "" {
		t.Error("a list field was accepted")
	}

	published := map[string]tuneChange{}
	for _, c := range changes {
		published[tuneChangeKey(c.Table, c.Row, c.Field)] = c
	}
	published["p"] = tuneChange{Table: "ProjectilesTune", Row: "AB_AS_AltFire_SpdDec_Projectile_BP", Field: "m_abilityDamage", Value: json.Number("8000.0")}
	setLiveTuneVersion(7, published)

	got := battleTuneText()
	for _, want := range []string{
		"DN_AbilityPulse_OTS_DT\tAB_AS_Per_Pls_EnDec_BP\tm_coolDown\tn\t25.0\n",
		"DN_Feats_AssaultHeavy_OTS_DT\tEnergyOnThrust\tm_enabling\ts\tOnAcquire()\n",
		"DN_GameModifiers_DT\tYGMT_TURBO_TDM\tm_feats\ts\tModifierSpeed;ModifierDamage\n",
		"DN_BattleReadyUpdate_DT\tdefaultRecruit\tm_minConectedTime\tn\t10.0\n",
	} {
		if !strings.Contains(got, want) {
			t.Errorf("battle servers: missing %q in\n%s", want, got)
		}
	}

	// The apply reply: the tuned rows inside their slot.
	var abilities map[string][]map[string]any
	if err := json.Unmarshal([]byte(liveTuneSetJSON(tuneSetAbilities, dreadconfig.AbilitiesTuneJSON())), &abilities); err != nil {
		t.Fatal(err)
	}
	if len(abilities) != 24 {
		t.Errorf("AbilitiesTune has %d tables, want all 24", len(abilities))
	}
	rowOf := func(rows []map[string]any, name string) map[string]any {
		for _, r := range rows {
			if r["Name"] == name {
				return r
			}
		}
		return nil
	}
	if r := rowOf(abilities["DN_AbilityPulse_OTS_DT"], "AB_AS_Per_Pls_EnDec_BP"); r == nil || r["m_coolDown"] != 25.0 {
		t.Errorf("apply reply: pulse cooldown %v, want 25", r["m_coolDown"])
	}
	if r := rowOf(abilities["DN_Projectile_OTS_DT"], "AB_AS_AltFire_SpdDec_Projectile_BP"); r == nil || r["m_abilityDamage"] != 8000.0 {
		t.Errorf("apply reply: the abilities' projectile copy did not get the Projectiles change: %v", r)
	}
	var feat map[string][]map[string]any
	if err := json.Unmarshal([]byte(liveTuneSetJSON(tuneSetFeats, dreadconfig.FeatsTuneJSON())), &feat); err != nil {
		t.Fatal(err)
	}
	if len(feat) != 75 || rowOf(feat["DN_Feats_AssaultHeavy"], "EnergyOnThrust") == nil {
		t.Errorf("FeatsTune: %d tables, or DN_Feats_AssaultHeavy/EnergyOnThrust missing", len(feat))
	}
}
