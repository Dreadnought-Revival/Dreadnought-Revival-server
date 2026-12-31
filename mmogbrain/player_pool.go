package main

import (
	"database/sql"
	"fmt"
	"regexp"
	"strings"
	"sync"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/matchmaker"
	"github.com/google/uuid"
	"github.com/sirupsen/logrus"
)

// Pools: a group that queues for the same match without being on the same
// side (operator 2026-12-26: "8 people set the command and if team lead queues
// they all join that match and the 8 players get balanced randomly over the
// teams").
//
//	/pool <name>   join the pool of that name; the first one in is its lead
//	/pool          who is in it
//	/pool leave    leave it
//
// When the lead presses Play, every member who can play is queued with one
// party id (matchmaker.PoolPartyPrefix). The matchmaker starts them in one
// match, deals them over the teams at random, and fills the rest with other
// players or bots.
//
// The members' clients show the search too (2026-12-31, showSearching): the
// message for it is a squad's, YA_SquadInfo State 1, sent with the empty squad
// id a player without a squad has. They are told in chat as well, and their
// connection is armed as for a squad.
//
// The match does not depend on it. The YA_Connect handler (0x142A271F5) checks
// no matchmaking state, and a squad member whose client ignored State 1 still
// travelled (see squad_matchmaking.go).
// Nor does it need a client that asked for a match: on 2026-12-26 a match was
// pushed 7 times to a player who had just signed in again and had not queued on
// that connection, and all 7 have a result in that match afterwards.
//
// Pools live in memory, like squads.

const (
	poolMaxMembers = 16 // 8 a side, the most a match takes by default
	poolHelp       = "/pool <name> - queue as a group for the same match, spread over both teams. Everyone types the same name, then the first one in presses Play. /pool - who is in it. /pool leave - leave it."
)

var poolNamePattern = regexp.MustCompile(`^[a-z0-9_-]{2,20}$`)

type playerPool struct {
	name    string
	id      string   // the party id of its queue entries
	members []string // in order of joining; the first is the lead
}

type poolHub struct {
	mu       sync.Mutex
	byName   map[string]*playerPool
	byPlayer map[string]*playerPool
	// leaveDue: this player's slot in a finished match was released when their
	// pool queued, so the YA_LeaveMatchmaking their client still sends for
	// that match must not take them out of the new search.
	leaveDue map[string]bool
}

var poolHubInstance = newPoolHub()

func newPoolHub() *poolHub {
	return &poolHub{byName: map[string]*playerPool{}, byPlayer: map[string]*playerPool{}, leaveDue: map[string]bool{}}
}

// poolTell sends a player one Server line, off the caller's goroutine (a
// variable for the tests).
var poolTell = func(pid, text string) {
	go func() {
		if peer := socialHubInstance.peerFor(socialID(pid)); peer != nil {
			serverReplyTo(peer, text)
		}
	}()
}

func poolName(pid string) string {
	if n := mmogPlayerStateForPID(pid).displayName; n != "" {
		return n
	}
	return "A player"
}

func poolNames(pids []string) string {
	names := make([]string, len(pids))
	for i, p := range pids {
		names[i] = poolName(p)
	}
	return strings.Join(names, ", ")
}

// membersOf is a copy of pid's pool name and members ("" when in none).
func (h *poolHub) membersOf(pid string) (string, []string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	p := h.byPlayer[squadPID(pid)]
	if p == nil {
		return "", nil
	}
	return p.name, append([]string(nil), p.members...)
}

// leads reports whether pid is the lead of a pool with others in it.
func (h *poolHub) leads(pid string) bool {
	_, members := h.membersOf(pid)
	return len(members) > 1 && members[0] == squadPID(pid)
}

// command runs "/pool <arg>" and returns the answer.
func (h *poolHub) command(playerPID, arg string) string {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	arg = strings.ToLower(arg)
	switch arg {
	case "":
		name, members := h.membersOf(pid)
		if name == "" {
			return "You are not in a pool. " + poolHelp
		}
		return fmt.Sprintf("Pool %s, %d of %d: %s. %s is the lead: when they press Play, everyone in the pool joins the same match.",
			name, len(members), poolMaxMembers, poolNames(members), poolName(members[0]))
	case "leave":
		if !h.leave(pid) {
			return "You are not in a pool."
		}
		return "You left the pool."
	}
	if !poolNamePattern.MatchString(arg) {
		return "A pool name is 2 to 20 letters, numbers, - or _, without spaces. Example: /pool friday"
	}
	if squadHubInstance.inSquad(pid) {
		return "Leave your squad first: a squad always plays on one side, a pool is spread over both."
	}
	if name, _ := h.membersOf(pid); name == arg {
		return "You are already in pool " + name + "."
	}
	h.mu.Lock()
	if p := h.byName[arg]; p != nil && len(p.members) >= poolMaxMembers {
		h.mu.Unlock()
		return fmt.Sprintf("Pool %s is full (%d players).", arg, poolMaxMembers)
	}
	h.mu.Unlock()
	h.leave(pid) // the pool they were in before
	h.mu.Lock()
	p := h.byName[arg]
	if p == nil {
		p = &playerPool{name: arg, id: matchmaker.PoolPartyPrefix + uuid.New().String()}
		h.byName[arg] = p
	}
	p.members = append(p.members, pid)
	h.byPlayer[pid] = p
	lead, count, party := p.members[0], len(p.members), p.id
	h.mu.Unlock()
	logrus.WithFields(logrus.Fields{"player": pid, "pool": party, "members": count}).Info("pool: joined")
	if lead == pid {
		return "Pool " + arg + " is made and you are its lead. The others type /pool " + arg + ". When everyone is in, press Play: you all join the same match, spread over both teams."
	}
	poolTell(lead, fmt.Sprintf("%s joined pool %s (%d players).", poolName(pid), arg, count))
	text := fmt.Sprintf("You joined pool %s (%d players). When %s presses Play, you all join the same match, spread over both teams. Stay in the hangar until then.",
		arg, count, poolName(lead))
	if partyWaiting(party) {
		text += " They are searching already; you join from the next match."
	}
	return text
}

// leave takes pid out of their pool, and out of its search. The next in line
// becomes the lead when the lead goes, which also stops the search. It reports
// whether pid was in one.
func (h *poolHub) leave(playerPID string) bool {
	pid := squadPID(playerPID)
	if h.leadCancelled(pid) { // their own client searches too
		squadHubInstance.disarm(pid)
		squadHubInstance.push(pid, buildMmogLeftQueuePayload(pid))
	}
	h.mu.Lock()
	delete(h.leaveDue, pid)
	p := h.byPlayer[pid]
	if p == nil {
		h.mu.Unlock()
		return false
	}
	wasLead := p.members[0] == pid
	delete(h.byPlayer, pid)
	kept := make([]string, 0, len(p.members))
	for _, m := range p.members {
		if m != pid {
			kept = append(kept, m)
		}
	}
	p.members = kept
	if len(kept) == 0 {
		delete(h.byName, p.name)
	}
	name, party := p.name, p.id
	h.mu.Unlock()

	if database := currentMmogPlayerStateDB(); database != nil && !wasLead {
		if res, err := database.Exec(`DELETE FROM queue_entries WHERE user_id=? AND party_id=? AND status='waiting'`, pid, party); err == nil {
			if n, _ := res.RowsAffected(); n > 0 {
				squadHubInstance.disarm(pid)
				squadHubInstance.push(pid, buildMmogLeftQueuePayload(pid))
			}
		}
	}
	logrus.WithFields(logrus.Fields{"player": pid, "pool": party, "members": len(kept)}).Info("pool: left")
	if len(kept) > 0 {
		text := fmt.Sprintf("%s left pool %s (%d left).", poolName(pid), name, len(kept))
		if wasLead {
			text += " You are the lead now."
		}
		poolTell(kept[0], text)
	}
	return true
}

// poolSearch is who queues along with a player pressing Play.
type poolSearch struct {
	party   string
	members []string // without the lead; empty = an ordinary solo queue
	leftOut []string // "name (why)"
}

// search picks who queues along with pid: the members of the pool they lead
// that can play now. A problem is the text for a refusal.
func (h *poolHub) search(playerPID, gameMode string, fleetType int32) (s poolSearch, problem string) {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	if !h.leads(pid) || squadHubInstance.inSquad(pid) {
		return s, ""
	}
	h.mu.Lock()
	p := h.byPlayer[pid]
	if p == nil {
		h.mu.Unlock()
		return s, ""
	}
	party, others := p.id, append([]string(nil), p.members[1:]...)
	h.mu.Unlock()

	database := currentMmogPlayerStateDB()
	for _, m := range others {
		finished, playing := poolMatchState(database, m)
		why := ""
		switch {
		case !squadHubInstance.isOnline(m):
			why = "offline"
		case squadHubInstance.inSquad(m):
			why = "in a squad"
		case inCustomRoom(m):
			why = "in a custom game"
		case playing:
			why = "still in a match"
		case queueFleetProblem(m, fleetType) != "":
			why = "no " + fleetTypeName(fleetType) + " fleet"
		}
		if why != "" {
			s.leftOut = append(s.leftOut, poolName(m)+" ("+why+")")
			poolTell(m, fmt.Sprintf("%s queued your pool without you: %s.", poolName(pid), why))
			continue
		}
		s.members = append(s.members, m)
		// Their client has not said it left the last match yet. That slot
		// would send them back to it, so it goes now.
		if len(finished) > 0 {
			if err := releaseMatchSlots(database, m, finished); err != nil {
				logrus.WithError(err).WithField("player", m).Warn("pool: could not release the slot of a finished match")
				continue
			}
			h.mu.Lock()
			h.leaveDue[m] = true
			h.mu.Unlock()
		}
	}
	if len(s.members) == 0 {
		return s, ""
	}
	s.party = party
	if mm := activeMatchmaker; mm != nil {
		if limit := mm.MaxPlayersFor(gameMode); 1+len(s.members) > limit {
			problem = fmt.Sprintf("Your pool has %d players and a match of this mode takes %d at most.", 1+len(s.members), limit)
			poolTell(pid, problem)
			return poolSearch{}, problem
		}
	}
	return s, ""
}

// poolMatchState sorts pid's slots in running matches: the ones they have
// finished (their result is in), and whether they are still playing one. A
// Team Elimination result comes in per round (see currentMmogMatchmakingStatus),
// so there it takes two rounds won by one side, or three.
func poolMatchState(database *sql.DB, pid string) (finished []string, playing bool) {
	if database == nil {
		return nil, false
	}
	type slot struct{ id, battleID, mode string }
	var slots []slot
	rows, err := database.Query(`SELECT m.id, m.battle_match_id, m.game_mode FROM match_slots s JOIN matches m ON m.id=s.match_id
		WHERE s.user_id=? AND m.status='active' AND datetime(m.created_at) >= datetime(?)`,
		pid, time.Now().UTC().Add(-matchmaker.MaxMatchLifetime).Format(time.RFC3339))
	if err != nil {
		return nil, false
	}
	for rows.Next() {
		var s slot
		if rows.Scan(&s.id, &s.battleID, &s.mode) == nil {
			slots = append(slots, s)
		}
	}
	_ = rows.Close()
	for _, s := range slots {
		var results, wins, losses int
		if s.battleID != "" {
			_ = database.QueryRow(`SELECT COUNT(*), COALESCE(SUM(outcome='win'),0), COALESCE(SUM(outcome='loss'),0)
				FROM battle_results WHERE user_id=? AND (match_id=? OR match_id LIKE ?||'-r%')`,
				pid, s.battleID, s.battleID).Scan(&results, &wins, &losses)
		}
		done := results > 0
		if s.mode == "TE" {
			done = wins >= 2 || losses >= 2 || results >= 3
		}
		if done {
			finished = append(finished, s.id)
		} else {
			playing = true
		}
	}
	return finished, playing
}

type queueEntryValues struct {
	mode             string
	tierMin, tierMax int32
	fleetType        int32
	party            string
	pvpOnly          bool
}

// insertQueueEntries queues the players in one transaction, each in place of
// the search they had: the matchmaker must not see half a pool. firstID is the
// first one's entry id.
func insertQueueEntries(database *sql.DB, firstID string, pids []string, v queueEntryValues) error {
	tx, err := database.Begin()
	if err != nil {
		return err
	}
	defer func() { _ = tx.Rollback() }()
	id := firstID
	for _, pid := range pids {
		if _, err := tx.Exec(`DELETE FROM queue_entries WHERE user_id=? AND status='waiting'`, pid); err != nil {
			return err
		}
		if _, err := tx.Exec(`INSERT INTO queue_entries(id,user_id,game_mode,tier_min,tier_max,fleet_type,status,party_id,pvp_only) VALUES(?,?,?,?,?,?,'waiting',?,?)`,
			id, pid, v.mode, v.tierMin, v.tierMax, v.fleetType, v.party, v.pvpOnly); err != nil {
			return err
		}
		id = uuid.New().String()
	}
	return tx.Commit()
}

// searchStarted makes the members' connections watch for the match and tells
// everyone. Called once the entries are written.
func (h *poolHub) searchStarted(playerPID string, s poolSearch, gameMode string, fleetType int32) {
	lead := squadPID(normalizedPlayerStatePID(playerPID))
	if len(s.members) == 0 {
		if len(s.leftOut) > 0 {
			poolTell(lead, "Nobody in your pool can join, so you queue alone: "+strings.Join(s.leftOut, ", ")+".")
		}
		return
	}
	mode := serverChatModeNames[gameMode]
	if mode == "" {
		mode = gameMode
	}
	for _, m := range s.members {
		squadHubInstance.armForMatch(m)
		showSearching(m, gameMode, fleetType)
		poolTell(m, fmt.Sprintf("%s queued your pool for %s (%s fleet). You join the match by yourself when it starts, so stay in the hangar. To stay out, press Cancel or type /pool leave.",
			poolName(lead), mode, fleetTypeName(fleetType)))
	}
	text := fmt.Sprintf("Your pool is queued: %d players, spread over both teams.", 1+len(s.members))
	if len(s.leftOut) > 0 {
		text += " Left out: " + strings.Join(s.leftOut, ", ") + "."
	}
	poolTell(lead, text)
	logrus.WithFields(logrus.Fields{"player": lead, "pool": s.party, "members": 1 + len(s.members), "left_out": len(s.leftOut),
		"mode": gameMode, "fleet_type": fleetType}).Info("pool: queued for matchmaking")
}

// noSquadID is the squad id of a client that is in no squad.
const noSquadID = "00000000000000000000000000000000"

// showSearching puts the client of a pool member, who did not press Play
// themself, into the search: the Searching display with its cancel button, on
// the fleet the pool plays.
//
// Read in the exe: the YA_SquadInfo handler (0x142A2BB64) drops a record whose
// ID is not the client's own squad id (+0x3A18). An all-zero ID reads as none
// (0x142A1D450), which is what a client without a squad has. State going 0 -> 1
// calls OnSquadPulledIntoMatchmaking (0xAAC1A0: sets the fleet, then Searching)
// if the player has a fleet of FleetType. No Users: with any, the client counts
// as in a squad (+0x3A60) in its chat, friends and Play screens. The handler
// acts on a CHANGE of State only and keeps the last one it was sent, so 0 goes
// out first. YA_LeftQueue and YA_ServerStarting end the display as for a player
// who pressed Play. For squad members this message is seen working in client
// logs; with the empty id it is not seen in a client yet. A client that does
// not take it stays as it was: idle until the match.
func showSearching(playerPID, gameMode string, fleetType int32) {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	record := squad{id: noSquadID, leader: noSquadID, gameMode: gameMode, fleetType: int(fleetType)}
	for _, state := range []int{0, 1} {
		record.state = state
		squadHubInstance.push(pid, buildSquadInfoPayload(&record))
	}
}

// showSearchingAgain is for a member whose client has just been put back to
// idle by the late leave of their last match, while the pool still searches.
func (h *poolHub) showSearchingAgain(playerPID string) {
	waiting := h.memberWaiting(playerPID)
	if waiting.state != "waiting" {
		return
	}
	var fleetType int32
	if err := currentMmogPlayerStateDB().QueryRow(`SELECT fleet_type FROM queue_entries WHERE id=?`, waiting.entryID).Scan(&fleetType); err == nil {
		showSearching(playerPID, waiting.gameMode, fleetType)
	}
}

// memberCancelled tells a member who presses Cancel, and the lead, that the
// pool searches on without them. Called before their entry is deleted.
func (h *poolHub) memberCancelled(playerPID string) {
	if h.memberWaiting(playerPID).state != "waiting" {
		return
	}
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	name, members := h.membersOf(pid)
	if len(members) == 0 {
		return
	}
	poolTell(pid, "You stepped out of this search. You are still in pool "+name+" for the next one.")
	poolTell(members[0], poolName(pid)+" stepped out of this search. The others in your pool are still searching.")
}

// memberWaiting is the search of the pool pid is in but does not lead, while it
// runs.
func (h *poolHub) memberWaiting(playerPID string) (status mmogMatchmakingStatus) {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	p := h.byPlayer[pid]
	if p == nil || p.members[0] == pid {
		h.mu.Unlock()
		return status
	}
	party := p.id
	h.mu.Unlock()
	database := currentMmogPlayerStateDB()
	if database == nil {
		return status
	}
	if err := database.QueryRow(`SELECT id, game_mode FROM queue_entries WHERE user_id=? AND party_id=? AND status='waiting'`,
		pid, party).Scan(&status.entryID, &status.gameMode); err == nil {
		status.state = "waiting"
	}
	return status
}

// leadCancelled stops the search of the pool pid leads, if one runs, and
// reports whether it did.
func (h *poolHub) leadCancelled(playerPID string) bool {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	p := h.byPlayer[pid]
	if p == nil || p.members[0] != pid {
		h.mu.Unlock()
		return false
	}
	party := p.id
	h.mu.Unlock()
	database := currentMmogPlayerStateDB()
	if database == nil {
		return false
	}
	var waiting []string
	rows, err := database.Query(`SELECT user_id FROM queue_entries WHERE party_id=? AND status='waiting'`, party)
	if err != nil {
		return false
	}
	for rows.Next() {
		var m string
		if rows.Scan(&m) == nil {
			waiting = append(waiting, m)
		}
	}
	_ = rows.Close()
	if len(waiting) == 0 {
		return false
	}
	if _, err := database.Exec(`DELETE FROM queue_entries WHERE party_id=? AND status='waiting'`, party); err != nil {
		logrus.WithError(err).WithField("pool", party).Warn("pool: could not stop the search")
		return false
	}
	for _, m := range waiting {
		if m == pid {
			continue
		}
		squadHubInstance.disarm(m)
		squadHubInstance.push(m, buildMmogLeftQueuePayload(m)) // for one who pressed Play too
		poolTell(m, poolName(pid)+" stopped the search of your pool.")
	}
	logrus.WithFields(logrus.Fields{"player": pid, "pool": party, "members": len(waiting)}).Info("pool: search stopped")
	return true
}

// routineLeaveDue reports whether the next YA_LeaveMatchmaking of pid is the
// late one of a match that was already closed for them.
func (h *poolHub) routineLeaveDue(playerPID string) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.leaveDue[squadPID(normalizedPlayerStatePID(playerPID))]
}

func (h *poolHub) takeRoutineLeave(playerPID string) bool {
	pid := squadPID(normalizedPlayerStatePID(playerPID))
	h.mu.Lock()
	defer h.mu.Unlock()
	due := h.leaveDue[pid]
	delete(h.leaveDue, pid)
	return due
}
