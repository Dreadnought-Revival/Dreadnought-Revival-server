package main

// Squad matchmaking.
//
// The client's YA_SquadInfo handler (0x142A2BB64) acts on a CHANGE of the
// squad's State (record +0x10; stored copy at player +0x3A28), verified from
// the transition code at 0x142A2BEF6:
//
//	new State 1  searching: looks up the player's fleet for FleetType
//	             (0x142A0ECA0) and calls OnSquadPulledIntoMatchmaking
//	             (0x142A156F0), flagging whether this client started it --
//	             "Game type %s; Matchmaking initiator name %s; Fleet to use %s"
//	new State 2  match found: "Squad Match has been found, battle server..."
//	new State 0  idle; with CancellingPlayerId/Name set, "Player %s canceled
//	             match making!"
//
// So: the leader's YA_SquadEnterMatchmaking (only the leader's: a member's is
// refused "not_squad_leader", operator 2026-11-10) queues EVERY member as one party
// (queue_entries.party_id; the matchmaker places a party whole and on one
// team) and pushes State 1 to all; a formed match pushes State 2; any
// member's YA_LeaveMatchmaking, or a member leaving the squad, dequeues the
// whole party and pushes State 0 naming them. The reply is read at the root:
// result "ok", or "squad_not_in_waiting_state" (0x142A2B933), or
// "invalid_fleet_type" -- OnSquadMatchmakingFailed (0x4BD280) shows the leader
// "Matchmaking aborted / The selected fleet is not available for all squad
// members". That one is sent when a member cannot field a fleet of the
// squad's type (2026-11-11, see match_fleet.go): the State 1 lookup above
// finds nothing on that member's client, which then stays on the fleet it
// had -- a member without a Veteran fleet played a Veteran match on Recruit
// ships.

import (
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/matchmaker"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/google/uuid"
	"github.com/sirupsen/logrus"
)

func buildSquadEnterMatchmakingReply(result string) []byte {
	b := protocol.AppendStringField(nil, "RT", "YA_SquadEnterMatchmaking")
	return protocol.AppendStringField(b, "result", result)
}

// enterSquadMatchmaking handles YA_SquadEnterMatchmaking.
func (h *squadHub) enterSquadMatchmaking(playerPID string, payload []byte) []byte {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	sq := h.squadOf(pid)
	// A squad of one (an invite nobody has accepted yet) does not keep a
	// pool's lead from queueing the pool (player_pool.go).
	if sq == nil || (len(sq.members) == 1 && sq.state == 0 && poolHubInstance.leads(pid)) {
		h.mu.Unlock()
		// Not in a squad (the client should not send this then): queue alone,
		// as before squads existed.
		return buildMmogEnterMatchmakingPayload("YA_SquadEnterMatchmaking", playerPID, payload)
	}
	if sq.state != 0 {
		h.mu.Unlock()
		return buildSquadEnterMatchmakingReply("squad_not_in_waiting_state")
	}
	// Only the leader queues the squad (operator 2026-11-10). GUESS: the
	// result string -- the client reads "ok" and "squad_not_in_waiting_state"
	// (0x142A2B933) and logs anything else as the reason.
	if sq.leader != pid {
		h.mu.Unlock()
		logrus.WithFields(logrus.Fields{"player": pid, "squad": sq.id, "leader": sq.leader}).Info("squad: queue refused -- not the leader")
		return buildSquadEnterMatchmakingReply("not_squad_leader")
	}
	squadID := sq.id
	toCheck := append([]string(nil), sq.members...)
	h.mu.Unlock()

	// The same mode resolution as a solo queue (buildMmogEnterMatchmakingPayload).
	gameMode := protocol.FirstNonEmptyString(payload, "GameType", "GameTypes", "GameMode")
	if matchmaker.IsWildcardGameMode(gameMode) {
		gameMode = matchmaker.DefaultGameMode
	}
	// Several modes ticked: "GameTypes" = "Onslaught TDM TER". Missing here
	// until 2026-12-14 (the solo path got it 12-13): 4 squad requests were
	// refused "invalid_gametype".
	if isMultiModeRequest(gameMode) {
		if m, listed := multiModeQueueChoice(currentMmogPlayerStateDB(), gameMode); m != "" {
			logrus.WithFields(logrus.Fields{"player": pid, "squad": squadID, "requested": listed, "queue": m}).
				Info("squad: several modes requested, queued for one")
			gameMode = m
		}
	}
	if !matchmaker.ValidGameMode(gameMode) {
		return buildSquadEnterMatchmakingReply("invalid_gametype")
	}
	gameMode = matchmaker.NormalizeGameMode(gameMode)
	// Closed for an update (queue_close.go), as for a solo queue. GUESS: the
	// result string; the client logs one it does not know.
	if closed, _ := queueClosedState(); closed {
		tellQueueClosed(pid, false)
		return buildSquadEnterMatchmakingReply("queue_closed")
	}
	database := currentMmogPlayerStateDB()
	// The squad queues with its leader's /pvp-only or /pvp choice
	// (queue_prefs.go; operator 2026-11-25).
	pvpOnly := queueEntryPvPOnly(database, pid, gameMode)
	fleetType := protocol.FirstInt32(payload, "FleetType")
	if fleetType < 1 || fleetType > 3 {
		fleetType = 1
		if database != nil {
			fleetType = queuedFleetType(database, pid, payload)
		}
	}

	// Every member, the leader included, must be able to field a fleet of
	// the squad's type: one their client was sent, with a ship in it.
	//
	// GUESS: which members the original server refused. The client's text
	// says "not available for all squad members", and a member whose client
	// was not sent the fleet does nothing on State 1 (verified), so a locked
	// fleet is certain to be meant. An EMPTY fleet is refused the same way:
	// the member could pick no ship, and "invalid_fleet_type" is the only
	// refusal the squad failure handler explains to the leader (any other
	// string is only logged).
	//
	// The members' fleets are read without h.mu (player state has its own
	// locks and the database one connection), so the squad is looked at
	// again afterwards and whoever joined meanwhile is checked too.
	checked := map[string]bool{}
	var members []string
	for attempt := 0; ; attempt++ {
		for _, m := range toCheck {
			if reason := queueFleetProblem(m, fleetType); reason != "" {
				logrus.WithFields(logrus.Fields{"player": pid, "squad": squadID, "member": m,
					"mode": gameMode, "fleet_type": fleetType, "reason": reason}).
					Warn("squad: queue refused -- a member cannot field the squad's fleet type")
				return buildSquadEnterMatchmakingReply("invalid_fleet_type")
			}
			checked[m] = true
		}
		h.mu.Lock()
		if sq = h.squadOf(pid); sq == nil || sq.state != 0 || sq.leader != pid {
			h.mu.Unlock()
			return buildSquadEnterMatchmakingReply("squad_not_in_waiting_state")
		}
		members = append([]string(nil), sq.members...)
		toCheck = nil
		for _, m := range members {
			if !checked[m] {
				toCheck = append(toCheck, m)
			}
		}
		if len(toCheck) == 0 {
			break // h.mu stays held: nobody unchecked is queued
		}
		h.mu.Unlock()
		if attempt >= 2 {
			return buildSquadEnterMatchmakingReply("squad_not_in_waiting_state")
		}
	}
	// Set before the entries are written: every slot of this search is as
	// new as this or newer.
	sq.searchFrom = time.Now().UTC().Format(time.DateTime)
	if database != nil {
		for _, m := range members {
			_, _ = database.Exec(`DELETE FROM queue_entries WHERE user_id=? AND status='waiting'`, m)
			if _, err := database.Exec(`INSERT INTO queue_entries(id,user_id,game_mode,tier_min,tier_max,fleet_type,status,party_id,pvp_only) VALUES(?,?,?,?,?,?,'waiting',?,?)`,
				uuid.New().String(), m, gameMode, 1, 5, fleetType, sq.id, pvpOnly); err != nil {
				_, _ = database.Exec(`DELETE FROM queue_entries WHERE party_id=?`, sq.id)
				h.mu.Unlock()
				logrus.WithError(err).WithField("squad", sq.id).Warn("squad: queue insert failed")
				return buildSquadEnterMatchmakingReply("queue_failed")
			}
		}
	}
	sq.state, sq.gameMode, sq.fleetType = 1, gameMode, int(fleetType)
	record := *sq
	record.members = members
	for _, m := range members {
		h.armed[m] = true
	}
	h.mu.Unlock()

	for _, m := range members {
		h.push(m, buildSquadInfoPayload(&record))
	}
	logrus.WithFields(logrus.Fields{"player": pid, "squad": record.id, "members": len(members),
		"mode": gameMode, "fleet_type": fleetType, "pvp_only": pvpOnly}).Info("squad: queued for matchmaking")
	announceQueueStarted(gameMode, fleetType, len(members), pvpOnly)
	return buildSquadEnterMatchmakingReply("ok")
}

// Every client sends YA_LeaveMatchmaking when it is back in the hangar after a
// match (p50 37 s after its result, p99 234 s), with the same empty body as a
// cancel. A leader who queues again before a slower member's has arrived had
// that routine message read as the member cancelling. In the logs of
// 2026-12-16..22 a squad queued ahead of a member's 16 times: 8 searches were
// cancelled "by" that member, and in 6 the match had formed first and the
// message threw one or two members out of it (the slot delete took every
// slot), so the squad played apart.
//
// What tells them apart is the slot: the routine message still holds one from
// a match older than the squad's search. A player who really presses cancel
// is in the hangar searching, so their old slot is long gone.

// postMatchSlots is the matches pid still holds a slot in from before their
// squad's last search; a YA_LeaveMatchmaking from them ends those and no more.
func (h *squadHub) postMatchSlots(playerPID string) []string {
	pid := normalizedPlayerStatePID(playerPID)
	h.mu.Lock()
	from := ""
	if sq := h.squadOf(squadPID(pid)); sq != nil {
		from = sq.searchFrom
	}
	h.mu.Unlock()
	database := currentMmogPlayerStateDB()
	if from == "" || database == nil {
		return nil
	}
	rows, err := database.Query(`SELECT match_id FROM match_slots WHERE user_id=? AND datetime(joined_at) < datetime(?)`, pid, from)
	if err != nil {
		return nil
	}
	defer func() { _ = rows.Close() }()
	var ids []string
	for rows.Next() {
		var id string
		if rows.Scan(&id) == nil {
			ids = append(ids, id)
		}
	}
	return ids
}

// leaveAfterMatch handles a squad member's post-match YA_LeaveMatchmaking:
// only the finished match's slot goes; the squad's search, this member's
// queue entry and a new match's slot stay.
func (h *squadHub) leaveAfterMatch(requestName, playerPID string, old []string) []byte {
	pid := normalizedPlayerStatePID(playerPID)
	if database := currentMmogPlayerStateDB(); database != nil {
		if err := releaseMatchSlots(database, pid, old); err != nil {
			return buildMmogMatchmakingErrorPayload(requestName, 2, "invalid_player", "queue leave failed")
		}
	}
	h.mu.Lock()
	var record *squad
	if sq := h.squadOf(squadPID(pid)); sq != nil && sq.state == 1 {
		r := *sq
		r.members = append([]string(nil), sq.members...)
		record = &r
	}
	h.mu.Unlock()
	// The YA_LeftQueue that answers every leave puts this client back to idle
	// while its squad still searches. The client acts on a CHANGE of State, so
	// 0 then 1 shows it the search again. GUESS: not seen in a client.
	if record != nil {
		idle := *record
		idle.state = 0
		h.push(squadPID(pid), buildSquadInfoPayload(&idle))
		h.push(squadPID(pid), buildSquadInfoPayload(record))
	}
	logrus.WithFields(logrus.Fields{"player": pid, "matches": len(old), "squad_searching": record != nil}).
		Info("squad: post-match queue leave, the squad's search goes on")
	return buildMmogMatchmakingPayload(requestName, mmogMatchmakingStatus{state: "left"})
}

// partyWaiting reports whether a squad still has players waiting in the queue
// (not yet placed in a match).
func partyWaiting(squadID string) bool {
	database := currentMmogPlayerStateDB()
	if database == nil {
		return false
	}
	var n int
	_ = database.QueryRow(`SELECT COUNT(*) FROM queue_entries WHERE party_id=? AND status='waiting'`, squadID).Scan(&n)
	return n > 0
}

// searchesClosed sets the named squads idle when the queue is closed under
// them (queue_close.go removes their entries). Without it they stayed
// "searching" and every later queue was refused squad_not_in_waiting_state.
func (h *squadHub) searchesClosed(squadIDs map[string]bool) {
	h.mu.Lock()
	var records []squad
	for id := range squadIDs {
		sq := h.squads[id]
		if sq == nil || sq.state != 1 {
			continue
		}
		sq.state = 0
		for _, m := range sq.members {
			h.armed[m] = false
		}
		r := *sq
		r.members = append([]string(nil), sq.members...)
		records = append(records, r)
	}
	h.mu.Unlock()
	for _, r := range records {
		for _, m := range r.members {
			h.push(m, buildSquadInfoPayload(&r))
		}
	}
}

// cancelSquadMatchmaking dequeues pid's whole squad if it is searching, and
// tells every member who cancelled. Reports whether it did.
func (h *squadHub) cancelSquadMatchmaking(playerPID string) bool {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	sq := h.squadOf(pid)
	if sq == nil || sq.state != 1 {
		h.mu.Unlock()
		return false
	}
	record := h.dequeueLocked(sq, pid)
	h.mu.Unlock()
	for _, m := range record.members {
		h.push(m, buildSquadInfoPayloadCancelled(&record, pid))
	}
	logrus.WithFields(logrus.Fields{"player": pid, "squad": record.id}).Info("squad: matchmaking cancelled")
	return true
}

// dequeueLocked removes a searching squad's queue entries and disarms its
// members. h.mu must be held. Returns a copy of the squad, now idle.
//
// A match may have formed for the search already (State is still 1 until the
// first member is told of it). The others' slots in it go too: they are told
// the search stopped, and a slot left behind sent such a member into that
// match on the squad's next search (2026-12-18 02:02). except is the player
// cancelling or going, whose own slots their request (or reconnect) handles.
func (h *squadHub) dequeueLocked(sq *squad, except string) squad {
	if database := currentMmogPlayerStateDB(); database != nil {
		_, _ = database.Exec(`DELETE FROM queue_entries WHERE party_id=?`, sq.id)
		for _, m := range sq.members {
			if m == except || sq.searchFrom == "" {
				continue
			}
			var ids []string
			if rows, err := database.Query(`SELECT match_id FROM match_slots WHERE user_id=? AND datetime(joined_at) >= datetime(?)`,
				m, sq.searchFrom); err == nil {
				for rows.Next() {
					var id string
					if rows.Scan(&id) == nil {
						ids = append(ids, id)
					}
				}
				_ = rows.Close()
			}
			if err := releaseMatchSlots(database, m, ids); err != nil {
				logrus.WithError(err).WithField("player", m).Warn("squad: could not release the match slot of a cancelled search")
			}
		}
	}
	sq.state = 0
	for _, m := range sq.members {
		h.armed[m] = false
	}
	record := *sq
	record.members = append([]string(nil), sq.members...)
	return record
}

// matchFound is called when a player's match-ready push goes out. The first
// member of a searching squad to get there flips the squad to State 2 for
// everyone. The server side goes back to idle at once so the squad can queue
// again; the client keeps 2 until the next State it is sent.
func (h *squadHub) matchFound(playerPID string) {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	sq := h.squadOf(pid)
	if sq == nil || sq.state != 1 {
		h.mu.Unlock()
		return
	}
	sq.state = 2
	record := *sq
	record.members = append([]string(nil), sq.members...)
	sq.state = 0
	h.mu.Unlock()
	for _, m := range record.members {
		h.push(m, buildSquadInfoPayload(&record))
	}
	logrus.WithFields(logrus.Fields{"squad": record.id, "members": len(record.members)}).Info("squad: match found")
}

// armForMatch tells a player's connection to start watching for a match --
// a custom room match its host has just started (custom_rooms.go). The
// connection then pushes YA_ServerStarting and YA_Connect as for a queue.
func (h *squadHub) armForMatch(playerPID string) {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	h.armed[pid] = true
	h.mu.Unlock()
}

// disarm tells a player's connection to stop watching for a match.
func (h *squadHub) disarm(playerPID string) {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	h.armed[pid] = false
	h.mu.Unlock()
}

// inSquad reports whether pid shares a squad with someone.
func (h *squadHub) inSquad(pid string) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	sq := h.squadOf(squadPID(pid))
	return sq != nil && len(sq.members) > 1
}

// takeArm reports whether a member's connection should start (1) or stop (-1)
// watching for a match, or neither (0).
func (h *squadHub) takeArm(playerPID string) int {
	pid := squadPID(playerPID)
	h.mu.Lock()
	defer h.mu.Unlock()
	v, ok := h.armed[pid]
	if !ok {
		return 0
	}
	delete(h.armed, pid)
	if v {
		return 1
	}
	return -1
}
