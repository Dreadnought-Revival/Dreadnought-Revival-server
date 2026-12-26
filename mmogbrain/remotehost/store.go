package remotehost

// Hosts in the database (tables match_host*, db/db.go). The database has one
// connection: every query is read out before the next one.

import (
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"
	"unicode"
)

// Host states.
const (
	StatePending = "pending" // asked to join; gets no match, player or tune data
	StateTrial   = "trial"   // approved, few matches, results off the leaderboard
	StateTrusted = "trusted"
	StatePaused  = "paused" // no new matches until the operator confirms
	StateRefused = "refused"
	StateBlocked = "blocked"
)

// Operator actions on a host.
const (
	ActionApprove = "approve" // pending -> trial
	ActionTrust   = "trust"
	ActionTrial   = "trial"
	ActionRefuse  = "refuse"
	ActionPause   = "pause"
	ActionResume  = "resume" // paused -> what it was; accepts address, machine and files as they are now
	ActionBlock   = "block"
	ActionUnblock = "unblock" // -> refused; the owner may ask again
)

// NextState applies an action, or says why it does not fit the state.
func NextState(from, pausedFrom, action string) (string, error) {
	in := func(states ...string) bool {
		for _, s := range states {
			if from == s {
				return true
			}
		}
		return false
	}
	switch {
	case action == ActionApprove && in(StatePending):
		return StateTrial, nil
	case action == ActionTrust && in(StatePending, StateTrial):
		return StateTrusted, nil
	case action == ActionTrial && in(StateTrusted):
		return StateTrial, nil
	case action == ActionRefuse && in(StatePending, StateTrial, StateTrusted, StatePaused):
		return StateRefused, nil
	case action == ActionPause && in(StateTrial, StateTrusted):
		return StatePaused, nil
	case action == ActionResume && in(StatePaused):
		if pausedFrom == StateTrusted {
			return StateTrusted, nil
		}
		return StateTrial, nil
	case action == ActionBlock && !in(StateBlocked):
		return StateBlocked, nil
	case action == ActionUnblock && in(StateBlocked):
		return StateRefused, nil
	}
	return "", fmt.Errorf("a %s host cannot be %s", from, map[string]string{
		ActionApprove: "approved", ActionTrust: "trusted", ActionTrial: "put on trial", ActionRefuse: "refused",
		ActionPause: "paused", ActionResume: "resumed", ActionBlock: "blocked", ActionUnblock: "unblocked",
	}[action])
}

// RequestTTL is how long an unanswered request stays open.
const RequestTTL = 7 * 24 * time.Hour

const timeLayout = "2006-01-02 15:04:05"

func stamp(t time.Time) string { return t.UTC().Format(timeLayout) }

func parseStamp(s string) time.Time {
	t, err := time.Parse(timeLayout, s)
	if err != nil {
		t, _ = time.Parse(time.RFC3339, s)
	}
	return t
}

// Host is one row of match_hosts.
type Host struct {
	ID            string  `json:"id"`
	PubKey        string  `json:"-"`
	Code          string  `json:"code"`
	Fingerprint   string  `json:"fingerprint"`
	Owner         string  `json:"owner"`
	OwnerName     string  `json:"owner_name"`
	State         string  `json:"state"`
	PausedFrom    string  `json:"paused_from,omitempty"`
	PauseReason   string  `json:"pause_reason,omitempty"`
	Note          string  `json:"note,omitempty"`
	OperatorRun   bool    `json:"operator_run"`
	MaxMatches    int     `json:"max_matches"` // the operator's limit; 0 = none
	Draining      bool    `json:"draining"`
	Info          Info    `json:"reported"`
	ApprovedHW    string  `json:"-"`
	ApprovedFiles string  `json:"-"`
	ApprovedIP    string  `json:"approved_ip,omitempty"`
	IP            string  `json:"ip"`
	Country       string  `json:"country"`
	Provider      string  `json:"provider"`
	RTTms         float64 `json:"rtt_ms"`
	LossPct       float64 `json:"loss_pct"`
	UDPOK         bool    `json:"udp_ok"`
	MeasuredAt    string  `json:"measured_at"` // the last UDP test
	Changed       string  `json:"changed,omitempty"`
	RequestedAt   string  `json:"requested_at"`
	DecidedAt     string  `json:"decided_at,omitempty"`
	DecidedBy     string  `json:"decided_by,omitempty"`
	LastSeen      string  `json:"last_seen,omitempty"`
}

const hostColumns = `id,pubkey,owner,owner_name,state,paused_from,pause_reason,note,operator_run,max_matches,draining,info,
	approved_hw,approved_files,approved_ip,ip,country,provider,rtt_ms,loss_pct,udp_ok,measured_at,changed,requested_at,decided_at,decided_by,last_seen`

type scanner interface{ Scan(...any) error }

func scanHost(s scanner) (Host, error) {
	var h Host
	var info string
	err := s.Scan(&h.ID, &h.PubKey, &h.Owner, &h.OwnerName, &h.State, &h.PausedFrom, &h.PauseReason, &h.Note, &h.OperatorRun,
		&h.MaxMatches, &h.Draining, &info, &h.ApprovedHW, &h.ApprovedFiles, &h.ApprovedIP, &h.IP, &h.Country, &h.Provider,
		&h.RTTms, &h.LossPct, &h.UDPOK, &h.MeasuredAt, &h.Changed, &h.RequestedAt, &h.DecidedAt, &h.DecidedBy, &h.LastSeen)
	if err != nil {
		return h, err
	}
	_ = json.Unmarshal([]byte(info), &h.Info)
	if raw, err := decodeKey(h.PubKey); err == nil {
		h.Code, h.Fingerprint = ShortCode(raw), Fingerprint(raw)
	}
	return h, nil
}

// ExpireRequests refuses requests older than RequestTTL.
func ExpireRequests(db *sql.DB, now time.Time) {
	_, _ = db.Exec(`UPDATE match_hosts SET state='refused', note='the request expired', decided_at=?, decided_by='expiry'
		WHERE state='pending' AND requested_at < ?`, stamp(now), stamp(now.Add(-RequestTTL)))
}

// List returns every host, open requests first.
func List(db *sql.DB) ([]Host, error) {
	rows, err := db.Query(`SELECT ` + hostColumns + ` FROM match_hosts
		ORDER BY CASE state WHEN 'pending' THEN 0 WHEN 'paused' THEN 1 WHEN 'trial' THEN 2 WHEN 'trusted' THEN 3 ELSE 4 END, requested_at DESC`)
	if err != nil {
		return nil, err
	}
	defer func() { _ = rows.Close() }()
	out := []Host{}
	for rows.Next() {
		h, err := scanHost(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, h)
	}
	return out, rows.Err()
}

// ErrNoHost: no host with that id or key.
var ErrNoHost = errors.New("no such host")

func get(db *sql.DB, where string, arg any) (Host, error) {
	h, err := scanHost(db.QueryRow(`SELECT `+hostColumns+` FROM match_hosts WHERE `+where, arg))
	if errors.Is(err, sql.ErrNoRows) {
		return h, ErrNoHost
	}
	return h, err
}

func Get(db *sql.DB, id string) (Host, error)       { return get(db, "id=?", id) }
func getByKey(db *sql.DB, key string) (Host, error) { return get(db, "pubkey=?", key) }

// OpenRequests counts the requests waiting for the operator.
func OpenRequests(db *sql.DB) int {
	var n int
	_ = db.QueryRow(`SELECT COUNT(*) FROM match_hosts WHERE state='pending' AND requested_at >= ?`,
		stamp(time.Now().Add(-RequestTTL))).Scan(&n)
	return n
}

// clean makes host-supplied text one bounded line without control or
// direction characters.
func clean(s string, max int) string {
	s = strings.Map(func(r rune) rune {
		if unicode.IsControl(r) || unicode.Is(unicode.Cf, r) || r == unicode.ReplacementChar {
			return ' '
		}
		return r
	}, s)
	if r := []rune(s); len(r) > max {
		s = string(r[:max])
	}
	return strings.TrimSpace(s)
}

func bounded(v, max int64) int64 {
	if v < 0 {
		return 0
	}
	return min(v, max)
}

func boundedF(v, max float64) float64 {
	if !(v >= 0) {
		return 0
	}
	return min(v, max)
}

// sanitizeInfo bounds everything a host says about itself.
func sanitizeInfo(i Info) Info {
	m := &i.Machine
	i.AgentVersion, i.WineVersion = clean(i.AgentVersion, 40), clean(i.WineVersion, 60)
	m.OS, m.Kernel, m.Arch, m.CPUModel = clean(m.OS, 80), clean(m.Kernel, 60), clean(m.Arch, 20), clean(m.CPUModel, 100)
	m.CPUs = int(bounded(int64(m.CPUs), 1024))
	m.MemTotalMB, m.DiskFreeMB = bounded(m.MemTotalMB, 1<<26), bounded(m.DiskFreeMB, 1<<32)
	f := &i.Files
	f.ManifestSHA, f.Digest, f.ModSHA = clean(f.ManifestSHA, 64), clean(f.Digest, 64), clean(f.ModSHA, 64)
	f.Total, f.Missing, f.Changed = int(bounded(int64(f.Total), 1e6)), int(bounded(int64(f.Missing), 1e6)), int(bounded(int64(f.Changed), 1e6))
	if len(f.Examples) > 10 {
		f.Examples = f.Examples[:10]
	}
	for k := range f.Examples {
		f.Examples[k] = clean(f.Examples[k], 200)
	}
	t := &i.SelfTest
	t.Error, t.Map, t.Mode = clean(t.Error, 300), clean(t.Map, 40), clean(t.Mode, 40)
	t.ReadySeconds, t.CPUPercent = boundedF(t.ReadySeconds, 3600), boundedF(t.CPUPercent, 100000)
	t.MemoryMB = int(bounded(int64(t.MemoryMB), 1<<20))
	i.PortStart, i.PortEnd = int(bounded(int64(i.PortStart), 65535)), int(bounded(int64(i.PortEnd), 65535))
	i.MaxMatches = int(bounded(int64(i.MaxMatches), 100))
	return i
}

// hardware names the machine as reported, to notice a change.
func hardware(i Info) string {
	m := i.Machine
	return fmt.Sprintf("%s, %d CPUs, %d GB", m.CPUModel, m.CPUs, (m.MemTotalMB+512)/1024)
}

// Hardware names a host's machine as it reported it.
func Hardware(i Info) string { return hardware(i) }
