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
	// Extra credits (host events, ribbons) go to performance, play time's to
	// base: PlayTime is RewardCategory 1 in the final table.
	f := &finalRules{params: p, score: 0, credits: 130}
	if base, perf := f.creditParts(1); base != 650 || perf != 130 {
		t.Errorf("extra credits: %d + %d, want 650 + 130", base, perf)
	}
	f = &finalRules{params: p, score: 0, credits: 130, playCredits: 100}
	if base, perf := f.creditParts(1); base != 750 || perf != 30 {
		t.Errorf("play time credits: %d + %d, want 750 + 30", base, perf)
	}
}

// Base Reward and Performance Reward split the scored XP by RewardCategory
// (0x5AD140): of the rows the host scores only PlayTime is Base. The split
// never changes what is paid.
func TestFinalRulesBaseAndPerformance(t *testing.T) {
	for _, row := range []string{"MatchEnd", "PlayTime"} {
		r, ok := findOriginalScoringRow(row)
		if !ok || r.RewardCategory == nil || *r.RewardCategory != 1 {
			t.Errorf("%s: RewardCategory is not 1 (Base)", row)
		}
	}
	p := originalScoringParams()
	for _, c := range []struct{ eventXP, playXP, base int32 }{
		{2285, 685, 685},
		{500, 0, 0},     // no play time
		{300, 300, 300}, // play time only
		{100, 300, 100}, // a capped total: never a negative performance
	} {
		split, all := battleRewards{}.withEventXP(c.eventXP), battleRewards{}.withEventXP(c.eventXP)
		split.final = &finalRules{params: p, score: 1500, credits: 200, matchEndXP: 200, playXP: c.playXP, playCredits: 60}
		all.final = &finalRules{params: p, score: 1500, credits: 200, matchEndXP: 200}
		for fleet := 1; fleet <= 3; fleet++ {
			for _, outcome := range []string{"win", "loss"} {
				got, before := split.poolsFor(outcome, 0, fleet), all.poolsFor(outcome, 0, fleet)
				if b, q := got.shipXP[xpPoolLayout.base], got.shipXP[xpPoolLayout.performance]; b != c.base || q != c.eventXP-c.base {
					t.Errorf("%+v: ship XP base %d performance %d, want %d and %d", c, b, q, c.base, c.eventXP-c.base)
				}
				if got.shipXP.total() != before.shipXP.total() || got.creditTotal() != before.creditTotal() ||
					got.freeXPPaid() != before.freeXPPaid() || rankXP(got.shipXP) != rankXP(before.shipXP) {
					t.Errorf("%+v %s fleet %d: the split changed what is paid", c, outcome, fleet)
				}
				for flown := 1; flown <= 5; flown++ {
					s := perFlownShipPools(got.shipXP, flown)
					if s[1]+s[2] != s[0] || s[1] < 0 || s[2] < 0 {
						t.Errorf("%+v, %d ships flown: base %d + performance %d, want %d", c, flown, s[1], s[2], s[0])
					}
				}
			}
		}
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
		// The bonus is the free XP Scoring line, which the client counts
		// (0x3FAFA0 leaves out pools 1-2 and 10-11 of every list).
		if got, want := pools.freeXP[xpPoolLayout.scoring], scoring*pct/100; got != want {
			t.Errorf("fleet %d: fleet free XP bonus %d, want %d%% of %d = %d", fleet, got, pct, scoring, want)
		}
		if pools.freeXP[poolFreeXPFleetBonus] != 0 || pools.freeXP[poolFreeXPFleetBoosted] != 0 {
			t.Errorf("fleet %d: bonus still in the uncounted pools 10/11", fleet)
		}
		if pools.freeXPPaid() != pools.freeXP.total() || pools.freeXP.total() < scoring*pct/100 {
			t.Errorf("fleet %d: paid %d, shown %d", fleet, pools.freeXPPaid(), pools.freeXP.total())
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

// The ship XP stored for a flown ship is what the client is told it earned
// (gains): its share plus Match Finish. They differed and "convert all ship
// XP" then failed "not enough ship XP".
func TestFinalRulesStoredShipXPMatchesThePush(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "00000000000000000000000000000c03"
	if err := seedMmogPlayerState(database, pid); err != nil {
		t.Fatal(err)
	}
	tx, err := database.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err := grantBattleRewards(tx, pid, 0, 0, 1000, 0, []int32{4242}, nil, []int32{4343}, 200, 200); err != nil {
		t.Fatal(err)
	}
	if err := tx.Commit(); err != nil {
		t.Fatal(err)
	}
	for ship, want := range map[int32]int32{4242: 1200, 4343: 200} {
		var xp int32
		_ = database.QueryRow(`SELECT xp FROM player_ship_xp WHERE user_id=? AND ship_id=?`, pid, ship).Scan(&xp)
		if xp != want {
			t.Errorf("ship %d stored %d XP, want %d", ship, xp, want)
		}
	}
}
