package matchmaker

import (
	"math/rand/v2"
	"strings"
)

// PoolPartyPrefix starts the party_id of a /pool (mmogbrain/player_pool.go,
// operator 2026-12-26): its players are placed in ONE match like a squad, but
// spread at random over the teams instead of on one side.
const PoolPartyPrefix = "pool:"

func isPoolGroup(g []queueEntry) bool {
	return len(g) > 0 && strings.HasPrefix(g[0].Party, PoolPartyPrefix)
}

// assignTeams puts the picked groups on teams. A squad or solo player goes
// whole to the smaller side. The players of a pool are dealt out one by one in
// random order, after everyone else, so they also even out what the squads
// left. Co-op modes (pvp false) are all team 1.
func assignTeams(picked [][]queueEntry, pvp bool) (entries []queueEntry, teams []int, perTeam map[int]int) {
	perTeam = map[int]int{}
	place := func(g []queueEntry) {
		team := 1
		if pvp && perTeam[2] < perTeam[1] {
			team = 2
		}
		for _, e := range g {
			entries = append(entries, e)
			teams = append(teams, team)
		}
		perTeam[team] += len(g)
	}
	var pooled []queueEntry
	for _, g := range picked {
		if pvp && isPoolGroup(g) {
			pooled = append(pooled, g...)
			continue
		}
		place(g)
	}
	rand.Shuffle(len(pooled), func(i, j int) { pooled[i], pooled[j] = pooled[j], pooled[i] })
	for _, e := range pooled {
		place([]queueEntry{e})
	}
	return entries, teams, perTeam
}
