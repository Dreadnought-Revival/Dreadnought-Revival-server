package main

import (
	"math"
	"strconv"
)

// The live game's end-of-match rules (operator 2026-12-18: "lets implement
// this", with the final scoring config and its write-up "How Dreadnought
// calculated match rewards"). The battle server computed everything; the
// backend stored what it reported. Here the host does steps 1-4 itself once it
// has the final table (per-event score/XP/credits, tier/veteran/premium
// multipliers, the 10,000 score cap -- scoring_original.go,
// ProcessScoringReward 0x42C550) and mmogbrain does step 5 from the same
// ScoringParamsTable:
//
//   - ship XP: what the player scored (the host's event XP, play time, ribbons)
//     goes to the ships flown, XPStandardShipXpPercentage (100%) of it; a
//     premium (hero) ship's share goes XPPremiumFreeXpPercentage (100%) to free
//     XP instead (XPPremiumShipXpPercentage 0).
//   - Match Finish (the MatchEnd row's RibbonXP: 200 TDM, 350 TE, 400 TER...)
//     to EVERY ship of the match's fleet, flown or not (AssignXPToAllShips 1);
//     a hero's to free XP like its other XP.
//   - fleet free XP bonus: FXPRecrMlt / FXPVetMlt / FXPLegMlt (5 / 7 / 10) % of
//     the XP scored in the match.
//   - credits: the CrBuckets amount for the final score (<=500: 650, <=1000:
//     1200, above: 1400) times the fleet's multiplier (Recruit 1.0, Veteran
//     1 + CRVetMlt% = 1.5, Legendary 1 + CRLegMlt% = 1.8). 650 x fleet is the
//     base, the rest is performance -- plus the per-event credits the host
//     awarded, play time credits and ribbon credits.
//   - the rewards page's Base Reward and Performance Reward lines split the
//     scored XP and credits by each event's RewardCategory
//     (AssignScoringReward 0x5AD140 -> 0x5A55B0 XP, 0x5A5540 credits). In the
//     final table only MatchEnd and PlayTime are Base (1); every other row is
//     Performance (2). FIXED 2026-12-26: all ship XP was sent as base, so its
//     Performance Reward always read 0, and play time credits were sent as
//     performance. The totals were right and stay the same.
//   - boosters and Elite on top, as before (boosters.go).
//
// Replaced: the placeholder base (1500/750 credits, 1000/500 XP, per kill),
// the calibration scales (XP x1.4, credits x1.6), free XP at 50% of ship XP,
// the 10% for unplayed fleet ships and the 2018 hero split (70/30 + 10% per
// hero). Those stay only for a host that reports no event XP (an older mod).
//
// GUESS where the write-up is silent:
//   - per-event credits are paid on top of the score bracket ("the main credit
//     payout comes from your final score");
//   - play time is the match's, from its server becoming ready (as before),
//     split evenly over the ships flown, each share with that ship's tier
//     bonus (ApplyTierBonus) and premium bonus; the veteran bonus is not
//     applied (which ships counted as Veteran is not known);
//   - the fleet free XP bonus is paid in FreeXPFleetBonus (its share of the
//     Scoring line) and FreeXPFleetBonusBoosted (its share of the booster
//     lines);
//   - ribbon XP and credits keep the table's values without multipliers;
//   - the end-screen awards (MVP, Supporter, Bloodthirst, Second Hand: 10
//     credits each) are not paid -- the host is not given those rows.

// finalRules is what a result needs from the final rules; nil params = the
// old formula.
type finalRules struct {
	params     *scoringParams
	score      int32 // the player's final match score
	credits    int32 // host event credits + play time credits + ribbon credits
	matchEndXP int32 // the MatchEnd ribbon XP in this mode, per fleet ship

	// Play time's part of the scored XP and of credits: the only scored part
	// that is Base Reward (RewardCategory 1), see above.
	playXP, playCredits int32
}

// creditBucket is the CrBuckets amount for a final score: the first bucket
// whose Threshold the score does not exceed, else the last.
func (p *scoringParams) creditBucket(score int32) int32 {
	if p == nil || len(p.CrBuckets) == 0 {
		return 0
	}
	for _, b := range p.CrBuckets {
		if int(score) <= b.Threshold {
			return int32(b.CR)
		}
	}
	return int32(p.CrBuckets[len(p.CrBuckets)-1].CR)
}

// fleetCreditPct is the fleet's credit multiplier in percent (100 Recruit).
func (p *scoringParams) fleetCreditPct(fleetType int) int32 {
	switch fleetType {
	case 2:
		return int32(100 + p.CRVetMlt)
	case 3:
		return int32(100 + p.CRLegMlt)
	}
	return 100
}

// fleetFreeXPPct is the fleet free XP bonus in percent of the match XP.
func (p *scoringParams) fleetFreeXPPct(fleetType int) int32 {
	switch fleetType {
	case 2:
		return int32(p.FXPVetMlt)
	case 3:
		return int32(p.FXPLegMlt)
	}
	return int32(p.FXPRecrMlt)
}

// shipEventMultiplierPct is the per-event multiplier the host applies
// (ProcessScoringReward), in percent: 100 + XPTierMlt per tier above I where
// the row has ApplyTierBonus, + XPPremiumMlt on a premium ship where it has
// ApplyPremiumMlt. The veteran part is left out (GUESS, see above).
func (p *scoringParams) shipEventMultiplierPct(tier int32, premium, tierBonus, premiumBonus bool) int32 {
	pct := int32(100)
	if tierBonus && tier > 1 {
		pct += (tier - 1) * int32(p.XPTierMlt)
	}
	if premium && premiumBonus {
		pct += int32(p.XPPremiumMlt)
	}
	return pct
}

// flownShipInfo is one ship flown in a match, for play time.
type flownShipInfo struct {
	tier    int32
	premium bool
}

// playTimeReward is the PlayTime row's XP and credits for secs seconds of the
// match, split evenly over the ships flown, each share with that ship's
// multiplier.
func playTimeReward(p *scoringParams, mode string, secs int, ships []flownShipInfo) (xp, credits int32) {
	r, ok := findOriginalScoringRow("PlayTime")
	if !ok || p == nil || secs <= 0 {
		return 0, 0
	}
	every := scoringValueFor(r.Parameters, "T")
	if every <= 0 {
		every = 30
	}
	if secs > 3600 {
		secs = 3600
	}
	ticks := float64(secs / every)
	if len(ships) == 0 {
		ships = []flownShipInfo{{tier: 1}}
	}
	tierBonus := r.ApplyTierBonus != nil && *r.ApplyTierBonus != 0
	premiumBonus := r.ApplyPremiumMlt != nil && *r.ApplyPremiumMlt != 0
	var x, c float64
	for _, s := range ships {
		m := float64(p.shipEventMultiplierPct(s.tier, s.premium, tierBonus, premiumBonus)) / 100
		share := ticks / float64(len(ships))
		x += share * float64(scoringValueFor(r.EventXP, mode)) * m
		c += share * float64(scoringValueFor(r.EventCredits, mode)) * m
	}
	return int32(math.Round(x)), int32(math.Round(c))
}

// matchEndRibbonXP is the Match Finish XP in mode (the MatchEnd row's
// RibbonXP), which every ship of the fleet earns.
func matchEndRibbonXP(mode string) int32 {
	if r, ok := findOriginalScoringRow("MatchEnd"); ok {
		return int32(scoringValueFor(r.RibbonXP, mode))
	}
	return 0
}

// finalCreditParts is the credit Scoring line under the final rules: base =
// the lowest bucket times the fleet multiplier plus the play time credits,
// performance = the rest of the score's bucket (same multiplier) plus the
// other extra credits. GUESS: how the original split the bucket is not known.
func (f *finalRules) creditParts(fleetType int) (base, performance int32) {
	p := f.params
	pct := p.fleetCreditPct(fleetType)
	scale := func(v int32) int32 { return int32(math.Round(float64(v) * float64(pct) / 100)) }
	floor := p.creditBucket(0)
	play := partOf(f.playCredits, f.credits)
	return scale(floor) + play, scale(p.creditBucket(f.score)) - scale(floor) + f.credits - play
}

// partOf is part, kept within 0..whole.
func partOf(part, whole int32) int32 {
	return max(0, min(part, whole))
}

func itoa32(v int32) string { return strconv.Itoa(int(v)) }
