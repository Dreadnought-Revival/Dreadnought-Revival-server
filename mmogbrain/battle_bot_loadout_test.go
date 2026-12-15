package main

import (
	"net/http"
	"net/http/httptest"
	"strconv"
	"strings"
	"testing"
)

// A bot copies a random player's fit of its own ship class and tier, never one
// of a player in its match, with class paths the host can load.
func TestBattleBotLoadoutSkipsPlayersInTheMatch(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const inMatch, other = "00000000000000000000000000000a01", "00000000000000000000000000000b02"
	const precast = 33489285 // Vigo, AssaultMedium tier 4
	for _, pid := range []string{inMatch, other} {
		if err := seedMmogPlayerState(database, pid); err != nil {
			t.Fatal(err)
		}
		if _, err := database.Exec(`INSERT INTO player_ship_loadouts(user_id,loadout_id,native_loadout_id,precast_loadout_id,ship_id,loadout_name,
			weapon_primary_id,ability_primary_id,perk_com_id,display_info) VALUES(?,1,'1',?,0,'x',100597794,83820637,117374978,
			'336462081#336461863#336462082#336461862;353239050;370016397;386793493;403570709')`, pid, precast); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := database.Exec(`INSERT INTO matches(id,game_mode,map,status,created_at,battle_match_id) VALUES('m1','TDM','X','active','2026-12-14T00:00:00Z','dn-match-1')`); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`INSERT INTO match_slots(match_id,user_id,team) VALUES('m1',?,1)`, inMatch); err != nil {
		t.Fatal(err)
	}
	botLoadoutCache.Lock()
	botLoadoutCache.byKey = nil
	botLoadoutCache.Unlock()

	class, tier := eyShipClassByKey["AssaultMedium"], int32(4)
	candidates := botLoadoutCandidates(class, tier)
	if len(candidates) != 2 {
		t.Fatalf("%d candidates for class %d tier %d, want 2", len(candidates), class, tier)
	}
	for i := 0; i < 20; i++ {
		req := httptest.NewRequest(http.MethodGet, "/battle/botloadout?class="+strconv.Itoa(int(class))+"&tier="+strconv.Itoa(int(tier))+"&precast=33489285&match=dn-match-1", nil)
		req.RemoteAddr = "127.0.0.1:5000"
		rec := httptest.NewRecorder()
		battleBotLoadoutHandler(rec, req)
		if rec.Code != http.StatusOK {
			t.Fatalf("status %d: %s", rec.Code, rec.Body.String())
		}
		body := rec.Body.String()
		for _, c := range candidates {
			if c.userID == inMatch && strings.HasSuffix(body, c.body) {
				t.Fatalf("picked the loadout of a player in the match")
			}
		}
		for _, want := range []string{
			"same_ship=1\n",
			"weapon_primary=/Game/Generic/Weapons/Dreadnought/Light/BP/T4/WP_DreadnoughtLPri01_weapon01_T4_BP.WP_DreadnoughtLPri01_weapon01_T4_BP_C\n",
			"perk_first=/Game/Generic/Officer/Perk/PRK_COM_AbiInc_EWShield_BP.PRK_COM_AbiInc_EWShield_BP_C\n",
			"pattern=/Game/Generic/VanityItems/",
			"mesh=/Game/Generic/VanityItems/",
			// The player's module goes with the controllers whose fire rules
			// cover it (data/ai/ability_rule_controllers.json).
			"ability_primary=/Game/Generic/Abilities/Dreadnought/Pri_BS_MG/AB_DN_Pri_BS_MG_Ability_BP.AB_DN_Pri_BS_MG_Ability_BP_C\n",
			"rulesrc=/Game/Generic/AI/PVE/Horde/Difficult/VH_AiHordeDreadnoughtLight_Behavior_Broadside_Hard_YAICtrl_BP.VH_AiHordeDreadnoughtLight_Behavior_Broadside_Hard_YAICtrl_BP_C\n",
		} {
			if !strings.Contains(body, want) {
				t.Errorf("missing %q in:\n%s", want, body)
			}
		}
		if strings.Contains(body, inMatch) || strings.Contains(body, other) {
			t.Fatalf("player id in the reply:\n%s", body)
		}
	}
}

// A module no controller has a fire rule for is not handed to a bot: it could
// not fire it (the bot keeps its own).
func TestBotLoadoutSkipsModulesWithoutARule(t *testing.T) {
	if _, _, got := botAbilityRuleSources("/Game/X/AB_Made_Up_Ability_T2_BP.AB_Made_Up_Ability_T2_BP_C"); len(got) != 0 {
		t.Fatalf("rule sources for a made-up module: %v", got)
	}
	body := botLoadoutBody([10]int32{100597794, 0, 999999999}, "")
	if strings.Contains(body, "ability_primary=") || strings.Contains(body, "rulesrc=") {
		t.Fatalf("unknown module offered:\n%s", body)
	}
	if fam, donor, got := botAbilityRuleSources("/Game/Generic/Abilities/Dreadnought/Pri_BS_MG/AB_DN_Pri_BS_MG_Ability_T3_BP.AB_DN_Pri_BS_MG_Ability_T3_BP_C"); len(got) == 0 ||
		fam != "AB_DN_Pri_BS_MG_Ability_BP" || donor != fam {
		t.Fatalf("tier variant: family %q donor %q sources %v", fam, donor, got)
	}
	// No _BP suffix: AB_DN_Int_Warp_Ability (a controller has its rule).
	if fam, _, got := botAbilityRuleSources("/Game/X/AB_DN_Int_Warp_Ability_T2.AB_DN_Int_Warp_Ability_T2_C"); fam != "AB_DN_Int_Warp_Ability" || len(got) == 0 {
		t.Fatalf("no-_BP module: family %q sources %v", fam, got)
	}
	// "Int_Cloak" must not lose its "_C".
	if fam, _, _ := botAbilityRuleSources("/Game/X/AB_SN_Int_Cloak_Static_Ability_BP.AB_SN_Int_Cloak_Static_Ability_BP_C"); fam != "AB_SN_Int_Cloak_Static_Ability_BP" {
		t.Fatalf("cloak family %q", fam)
	}
	// A module no controller has a rule for borrows a similar module's.
	fam, donor, got := botAbilityRuleSources("/Game/X/AB_DN_Per_Pls_ArInc_BP.AB_DN_Per_Pls_ArInc_BP_C")
	if donor == fam || donor == "" || len(got) == 0 {
		t.Fatalf("borrowing: family %q donor %q sources %v", fam, donor, got)
	}
}

// The reply names the borrowed rule so the host can file it under the module.
func TestBotLoadoutSendsRuleAliases(t *testing.T) {
	for id, e := range botItemPathsForTest() {
		if strings.Contains(e, "AB_DN_Per_Pls_ArInc_BP") {
			body := botLoadoutBody([10]int32{100597794, 0, id}, "")
			if !strings.Contains(body, "rulealias=AB_DN_Per_Pls_ArInc_BP ") || !strings.Contains(body, "ability_primary=") {
				t.Fatalf("no alias for a borrowed rule:\n%s", body)
			}
			return
		}
	}
	t.Skip("no AB_DN_Per_Pls_ArInc item in the conversion table")
}

func botItemPathsForTest() map[int32]string {
	botItemClassPath(1)
	return botItemPaths.byID
}
