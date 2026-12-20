package main

import "testing"

// The live game's end-of-match rules (final_rewards.go), checked against the
// operator's write-up of the final scoring config.
func TestFinalRulesCreditBuckets(t *testing.T) {
	p := originalScoringParams()
	if p == nil {
		t.Fatal("the final table has no ScoringParamsTable")
	}
	for _, c := range []struct {
		score   int32
		fleet   int
		base    int32
		perfMin int32
	}{
		{400, 1, 650, 0},          // 0-500: 650, Recruit x1.0
		{800, 1, 650, 1200 - 650}, // 501-1000: 1200
		{5000, 1, 650, 1400 - 650},
		{5000, 2, 975, 2100 - 975},   // Veteran x1.5
		{5000, 3, 1170, 2520 - 1170}, // Legendary x1.8
	} {
		f := &finalRules{params: p, score: c.score}
		base, perf := f.creditParts(c.fleet)
		if base != c.base || perf != c.perfMin {
			t.Errorf("score %d fleet %d: credits %d + %d, want %d + %d", c.score, c.fleet, base, perf, c.base, c.perfMin)
		}
	}
	// Extra credits (host events, play time, ribbons) go to performance.
	f := &finalRules{params: p, score: 0, credits: 130}
	if base, perf := f.creditParts(1); base != 650 || perf != 130 {
		t.Errorf("extra credits: %d + %d, want 650 + 130", base, perf)
	}
}

func TestFinalRulesPools(t *testing.T) {
	p := originalScoringParams()
	r := battleRewards{}.withEventXP(1000)
	r.final = &finalRules{params: p, score: 1500, matchEndXP: 200}
	for fleet, pct := range map[int]int32{1: 5, 2: 7, 3: 10} {
		pools := r.poolsFor("loss", 0, fleet)
		scoring := pools.shipXP[xpPoolLayout.scoring]
		if scoring != 1000 {
			t.Errorf("fleet %d: ship XP scoring %d, want the 1000 scored (no scale)", fleet, scoring)
		}
		if got, want := pools.freeXP[poolFreeXPFleetBonus], scoring*pct/100; got != want {
			t.Errorf("fleet %d: fleet free XP bonus %d, want %d%% of %d = %d", fleet, got, pct, scoring, want)
		}
		if pools.freeXPPaid() < pools.freeXP[poolFreeXPFleetBonus] {
			t.Errorf("fleet %d: the fleet bonus is not paid", fleet)
		}
	}
	// Ships not flown earn Match Finish only.
	if u := r.unplayedShipPools("loss", 1); u.total() != 200 {
		t.Errorf("unplayed ship: %d, want Match Finish 200", u.total())
	}
}

// A hero's XP goes 100% to free XP, and every hero of the fleet (flown or
// idle) also earns Match Finish as free XP; no 2018 fleet bonus.
func TestFinalRulesHeroShips(t *testing.T) {
	p := originalScoringParams()
	const flownHero, idleHero, line = int32(0x03000001), int32(0x03000002), int32(0x01000001)
	var perShip rewardPools
	perShip[xpPoolLayout.scoring], perShip[xpPoolLayout.base] = 600, 600
	h := heroRewards(perShip, perShip, []int32{line, flownHero, idleHero}, []int32{flownHero},
		&finalRules{params: p, matchEndXP: 200})
	if got := h.ship[flownHero].total(); got != 0 {
		t.Errorf("flown hero ship XP %d, want 0 (XPPremiumShipXpPercentage 0)", got)
	}
	if got := h.free[flownHero].total(); got != 800 {
		t.Errorf("flown hero free XP %d, want its 600 + Match Finish 200", got)
	}
	if got := h.free[idleHero].total(); got != 200 {
		t.Errorf("idle hero free XP %d, want Match Finish 200", got)
	}
	if h.freeXP != 1000 {
		t.Errorf("hero free XP %d, want 1000", h.freeXP)
	}
	for _, k := range []int32{flownHero, idleHero} {
		if h.free[k][poolFreeXPFleetBonus] != 0 {
			t.Errorf("hero %x still gets the 2018 fleet bonus", k)
		}
	}
}

// Play time: 40 XP + 10 credits per 30 s in TDM, with the tier bonus
// (ApplyTierBonus): a tier III ship x1.4, so 300 s = 10 ticks = 560 XP, 140 CR.
func TestFinalRulesPlayTime(t *testing.T) {
	p := originalScoringParams()
	xp, cr := playTimeReward(p, "TDM", 300, []flownShipInfo{{tier: 3}})
	if xp != 560 || cr != 140 {
		t.Errorf("TDM tier III 300 s: %d XP %d CR, want 560 / 140", xp, cr)
	}
	// Split over two ships: tier I (x1.0) and a tier V hero (x1.8 + 0.2).
	xp, _ = playTimeReward(p, "TDM", 300, []flownShipInfo{{tier: 1}, {tier: 5, premium: true}})
	if want := int32(5*40*1.0 + 5*40*2.0); xp != want {
		t.Errorf("two ships: %d XP, want %d", xp, want)
	}
}
