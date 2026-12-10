package main

// Whether a player joining a battle server was put into that match.
//
// The battle server lets in anyone who connects; it has no backend and no
// player list. So a client holding a stale YA_Connect joins whatever host now
// listens on that port: on 2026-12-09 19:09 a Legendary TDM squad member was
// sent to his finished match's port 7903, his own queue leave stopped that
// host, the port went to a Veteran Turbo TDM formed 16 s later, and he played
// that match instead of his squad's (the stale push itself is fixed in
// currentMmogMatchmakingStatus). The host asks /battle/player for every
// joining player anyway; its member= line tells the battle-server mod to turn
// away a player this match was never given.
//
// Membership is match_members (db.go): every slot the server ever created for
// the match. Not match_slots, whose rows the player's own routine queue leave
// deletes -- a player reconnecting into their running match, whose hangar
// sent that leave before the travel, must still count.

// battleMatchMember reports whether the server put pid into the match the
// host calls battleMatchID (its -MatchID), and whether that match is known at
// all: a host whose match id is not in matches (a test or hand-started host)
// gets no answer, and the mod then lets everyone in.
func battleMatchMember(pid, battleMatchID string) (member, known bool) {
	database := currentMmogPlayerStateDB()
	if database == nil || pid == "" || battleMatchID == "" {
		return false, false
	}
	var matchID string
	if err := database.QueryRow(`SELECT id FROM matches WHERE battle_match_id=? LIMIT 1`, battleMatchID).Scan(&matchID); err != nil {
		return false, false
	}
	var n int
	if err := database.QueryRow(`SELECT COUNT(*) FROM match_members WHERE match_id=? AND user_id=?`, matchID, pid).Scan(&n); err != nil {
		return false, false // unreadable: no verdict, rather than a wrong one
	}
	return n > 0, true
}
