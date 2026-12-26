package remotehost

// Matches on hosts: choosing one, giving the order, what became of it, and the
// mod's relayed calls.
//
// A player's permanent id never reaches a remote host: each gets a random id
// of the same form for that match (match_host_aliases), put into the travel
// address and translated back here.

import (
	"bytes"
	"database/sql"
	"encoding/json"
	"net/http"
	"net/url"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/google/uuid"
)

// InstancePrefix marks a match's instance_id as a remote host's order.
const InstancePrefix = "remote:"

var (
	orderIDPattern = regexp.MustCompile(`^[a-z0-9-]{8,64}$`)
	hexID          = regexp.MustCompile(`^[0-9a-f]{32}$`)
)

// Placement is a match a host has started.
type Placement struct {
	HostID     string
	Trial      bool
	IP         string
	Port       int
	InstanceID string
	MatchID    string // the battle server's match id
}

type orderRow struct {
	hostID, matchID  string
	port             int
	ready            bool
	createdAt, ended time.Time
}

func (m *Manager) openOrders(hostID string) map[string]orderRow {
	out := map[string]orderRow{}
	rows, err := m.cfg.DB().Query(`SELECT order_id, battle_match_id, port, ready, created_at FROM match_host_orders
		WHERE host_id=? AND ended_at=''`, hostID)
	if err != nil {
		return out
	}
	defer func() { _ = rows.Close() }()
	for rows.Next() {
		var id, created string
		o := orderRow{hostID: hostID}
		if rows.Scan(&id, &o.matchID, &o.port, &o.ready, &created) == nil {
			o.createdAt = parseStamp(created)
			out[id] = o
		}
	}
	return out
}

func (m *Manager) order(orderID string) (orderRow, bool) {
	var o orderRow
	var created, ended string
	err := m.cfg.DB().QueryRow(`SELECT host_id, battle_match_id, port, ready, created_at, ended_at FROM match_host_orders WHERE order_id=?`, orderID).
		Scan(&o.hostID, &o.matchID, &o.port, &o.ready, &created, &ended)
	if err != nil {
		return o, false
	}
	o.createdAt = parseStamp(created)
	if ended != "" {
		o.ended = parseStamp(ended)
	}
	return o, true
}

func (m *Manager) endOrder(orderID string) {
	_, _ = m.cfg.DB().Exec(`UPDATE match_host_orders SET ended_at=? WHERE order_id=? AND ended_at=''`, stamp(m.now()), orderID)
}

// candidate is a host as the choice sees it.
func (m *Manager) candidate(h Host, openCount int) Candidate {
	c := Candidate{HostID: h.ID, Owner: h.Owner, State: h.State, OperatorRun: h.OperatorRun, Draining: h.Draining,
		FilesOK: m.filesOK(h.Info), SelfTestOK: h.Info.SelfTest.OK && h.Info.Protocol == ProtocolVersion,
		Reachable: h.UDPOK && m.now().Sub(parseStamp(h.MeasuredAt)) < probeFresh,
		Running:   openCount, Limit: h.MaxMatches, RTTms: h.RTTms, LossPct: h.LossPct}
	m.mu.Lock()
	defer m.mu.Unlock()
	if p := m.hosts[h.ID]; p != nil {
		c.Connected = m.now().Sub(p.lastSeen) < connectedFor
		c.CanStart, c.AgentLimit = p.canStart, p.limit
		c.CoolingDown = m.now().Before(p.coolUntil)
	}
	return c
}

// Place puts the match on the best host that may take it. false: none could;
// the caller uses the local host. It waits up to startWait for the host to
// report the start, holding no database connection while it does.
func (m *Manager) Place(spec MatchSpec) (Placement, bool) {
	db := m.cfg.DB()
	if db == nil {
		return Placement{}, false
	}
	rows, err := db.Query(`SELECT ` + hostColumns + ` FROM match_hosts WHERE state IN ('trial','trusted')`)
	if err != nil {
		return Placement{}, false
	}
	var hosts []Host
	for rows.Next() {
		if h, err := scanHost(rows); err == nil {
			hosts = append(hosts, h)
		}
	}
	_ = rows.Close()
	if len(hosts) == 0 {
		return Placement{}, false
	}

	type choice struct {
		h     Host
		open  map[string]orderRow
		score float64
	}
	var choices []choice
	for _, h := range hosts {
		open := m.openOrders(h.ID)
		c := m.candidate(h, len(open))
		if why := eligible(c, spec); why != "" {
			m.cfg.Log.WithField("host", h.ID).WithField("why", why).Debug("match hosts: not chosen")
			continue
		}
		choices = append(choices, choice{h, open, Score(c, spec.Players)})
	}
	sort.SliceStable(choices, func(i, j int) bool { return choices[i].score > choices[j].score })

	// One try: a second wait would hold up the matchmaker.
	for _, c := range choices {
		port := freePort(c.h.Info.PortStart, c.h.Info.PortEnd, c.open)
		if port == 0 {
			continue
		}
		return m.start(c.h, port, spec)
	}
	return Placement{}, false
}

func freePort(start, end int, open map[string]orderRow) int {
	if start < 1024 || end > 65535 {
		return 0
	}
	used := map[int]bool{}
	for _, o := range open {
		used[o.port] = true
	}
	for p := start; p <= end; p++ {
		if !used[p] {
			return p
		}
	}
	return 0
}

func (m *Manager) start(h Host, port int, spec MatchSpec) (Placement, bool) {
	db := m.cfg.DB()
	orderID, matchID := uuid.NewString(), uuid.NewString()
	if _, err := db.Exec(`INSERT INTO match_host_orders(order_id,host_id,battle_match_id,port,created_at) VALUES(?,?,?,?,?)`,
		orderID, h.ID, matchID, port, stamp(m.now())); err != nil {
		m.cfg.Log.WithError(err).Warn("match hosts: order not saved")
		return Placement{}, false
	}
	m.AddPlayers(matchID, spec.Players)
	result := make(chan OrderResult, 1)
	m.mu.Lock()
	p := m.presenceLocked(h.ID)
	p.results[orderID] = result
	m.queueLocked(p, Order{Type: OrderStart, ID: orderID, MatchID: matchID, Mode: spec.Mode, Map: spec.Map, Port: port,
		MaxPlayers: spec.MaxPlayers, FleetTier: spec.FleetTier, TeamSize: spec.TeamSize, TeamAI: spec.TeamAI})
	m.mu.Unlock()

	fail := func(why string) (Placement, bool) {
		m.cfg.Log.WithField("host", h.ID).WithField("why", why).Warn("match hosts: start failed; using another host")
		m.endOrder(orderID)
		m.mu.Lock()
		delete(p.results, orderID)
		p.coolUntil = m.now().Add(coolDown)
		m.queueLocked(p, Order{Type: OrderStop, ID: orderID})
		m.mu.Unlock()
		return Placement{}, false
	}
	select {
	case res := <-result:
		if !res.OK {
			return fail(res.Error)
		}
	case <-time.After(startWait):
		return fail("no answer")
	}
	m.cfg.Log.WithField("host", h.ID).WithField("port", port).WithField("mode", spec.Mode).Info("match hosts: match started on a remote host")
	return Placement{HostID: h.ID, Trial: h.State == StateTrial, IP: h.IP, Port: port, InstanceID: InstancePrefix + orderID, MatchID: matchID}, true
}

// State says what became of a remote instance, in the matchmaker's terms.
// known false: cannot tell yet.
func (m *Manager) State(instanceID string) (known, ready, running bool) {
	id := strings.TrimPrefix(instanceID, InstancePrefix)
	o, ok := m.order(id)
	if !ok || !o.ended.IsZero() {
		return true, false, false
	}
	now := m.now()
	m.mu.Lock()
	var seen time.Time
	var rm RunningMatch
	listed := false
	if p := m.hosts[o.hostID]; p != nil {
		seen = p.lastSeen
		rm, listed = p.running[id]
	}
	m.mu.Unlock()
	switch {
	case seen.IsZero() && now.Sub(m.started) < goneAfter:
		return false, false, false // just restarted: the host has not reported
	case now.Sub(seen) >= goneAfter:
	case listed:
		return true, rm.Ready, true
	case now.Sub(o.createdAt) < orderGrace:
		return false, false, false
	}
	m.endOrder(id)
	return true, false, false
}

// Stop ends a remote match.
func (m *Manager) Stop(instanceID string) {
	id := strings.TrimPrefix(instanceID, InstancePrefix)
	o, ok := m.order(id)
	if !ok {
		return
	}
	m.endOrder(id)
	m.mu.Lock()
	m.queueLocked(m.presenceLocked(o.hostID), Order{Type: OrderStop, ID: id})
	m.mu.Unlock()
}

// StopHost ends every match of a host (refused, blocked).
func (m *Manager) StopHost(hostID string) {
	for id := range m.openOrders(hostID) {
		m.Stop(InstancePrefix + id)
	}
}

// AddPlayers gives each player an id for this match.
func (m *Manager) AddPlayers(battleMatchID string, players []string) {
	for _, pid := range players {
		if _, err := m.cfg.DB().Exec(`INSERT OR IGNORE INTO match_host_aliases(battle_match_id,user_id,alias) VALUES(?,?,?)`,
			battleMatchID, pid, randomHex(16)); err != nil {
			m.cfg.Log.WithError(err).Warn("match hosts: match id for a player not saved")
		}
	}
}

// JoinAllowed reports whether these players may be put into a running match of
// the host: it takes matches, and none of them owns it.
func (m *Manager) JoinAllowed(hostID string, players []string) bool {
	h, err := Get(m.cfg.DB(), hostID)
	if err != nil || (h.State != StateTrial && h.State != StateTrusted) || h.Draining {
		return false
	}
	for _, p := range players {
		if p == h.Owner {
			return false
		}
	}
	return true
}

// AliasFor is the id player pid has in the match, "" when the match is not on
// a remote host.
func AliasFor(db *sql.DB, battleMatchID, pid string) string {
	var a string
	_ = db.QueryRow(`SELECT alias FROM match_host_aliases WHERE battle_match_id=? AND user_id=?`, battleMatchID, pid).Scan(&a)
	return a
}

func (m *Manager) aliases(battleMatchID string) map[string]string { // alias -> pid
	out := map[string]string{}
	rows, err := m.cfg.DB().Query(`SELECT alias, user_id FROM match_host_aliases WHERE battle_match_id=?`, battleMatchID)
	if err != nil {
		return out
	}
	defer func() { _ = rows.Close() }()
	for rows.Next() {
		var a, pid string
		if rows.Scan(&a, &pid) == nil {
			out[a] = pid
		}
	}
	return out
}

// baseMatchID strips the mod's "-r<n>" of a later round.
func baseMatchID(id string) string {
	if i := strings.LastIndex(id, "-r"); i > 0 {
		if _, err := strconv.Atoi(id[i+2:]); err == nil {
			return id[:i]
		}
	}
	return id
}

// Which relayed calls name a match, and which a player.
var (
	matchPaths = map[string]bool{"/battle/botloadout": true, "/battle/havoc": true, "/battle/loadout": true, "/battle/player": true, "/battle/result": true}
	pidPaths   = map[string]bool{"/battle/havoc": true, "/battle/loadout": true, "/battle/player": true, "/battle/result": true}
)

// battle answers one relayed call: only the host that was given the match,
// only for that match and its players.
func (m *Manager) battle(w http.ResponseWriter, _ *http.Request, body []byte, host Host) {
	var req BattleRequest
	if err := json.Unmarshal(body, &req); err != nil || !RelayPaths[req.Path] || !orderIDPattern.MatchString(req.OrderID) {
		refuse(w, http.StatusBadRequest, "bad request")
		return
	}
	if host.State == StatePending {
		refuse(w, http.StatusForbidden, "this host is pending")
		return
	}
	o, ok := m.order(req.OrderID)
	now := m.now()
	if !ok || o.hostID != host.ID {
		refuse(w, http.StatusForbidden, "not your match")
		return
	}
	if (!o.ended.IsZero() && now.Sub(o.ended) > relayAfter) || now.Sub(o.createdAt) > orderMaxAge {
		refuse(w, http.StatusForbidden, "the match is over")
		return
	}
	q, err := url.ParseQuery(req.Query)
	if err != nil {
		refuse(w, http.StatusBadRequest, "bad request")
		return
	}
	for k, v := range q { // one value each
		q[k] = v[:1]
	}
	if matchPaths[req.Path] && baseMatchID(q.Get("match")) != o.matchID {
		refuse(w, http.StatusForbidden, "not your match")
		return
	}
	aliases := m.aliases(o.matchID)
	if pidPaths[req.Path] {
		pid, ok := aliases[strings.ToLower(q.Get("pid"))]
		if !ok {
			refuse(w, http.StatusForbidden, "not a player of this match")
			return
		}
		q.Set("pid", pid)
	}
	status, ctype, out := m.cfg.Battle(OrderRef{HostID: host.ID, OrderID: req.OrderID, BattleMatchID: o.matchID, Trial: host.State == StateTrial},
		req.Path, q.Encode())
	// No permanent id leaves in an answer either.
	for alias, pid := range aliases {
		out = bytes.ReplaceAll(out, []byte(pid), []byte(alias))
		out = bytes.ReplaceAll(out, []byte(protocol.DenormalizePlayerPID(pid)), []byte(alias))
	}
	if ctype != "" {
		w.Header().Set("Content-Type", ctype)
	}
	w.WriteHeader(status)
	_, _ = w.Write(out)
}

// PolicyFlag (server_flags, set on the dashboard) says when remote hosts are
// used: "overflow" (default) only when the local host does not take the match,
// "prefer" first whenever one may.
const PolicyFlag = "remote_hosts_policy"

// Prefer reports the "prefer" policy.
func (m *Manager) Prefer() bool {
	db := m.cfg.DB()
	if db == nil {
		return false
	}
	var v string
	_ = db.QueryRow(`SELECT value FROM server_flags WHERE name=?`, PolicyFlag).Scan(&v)
	return v == "prefer"
}
