package remotehost

// Manager holds what is only true while the server runs: which hosts are
// connected, their queued orders and the measurements in flight.

import (
	"database/sql"
	"encoding/base64"
	"errors"
	"net/http"
	"os"
	"path/filepath"
	"sync"
	"time"

	"github.com/sirupsen/logrus"
)

// OrderRef names the match a relayed call belongs to.
type OrderRef struct {
	HostID, OrderID, BattleMatchID string
	Trial                          bool
}

type Config struct {
	DB func() *sql.DB
	// FilesDir holds manifest.json and wer.dll (scripts/make-host-files.sh).
	FilesDir string
	// Authenticate checks an owner's sign-in token at enrolment.
	Authenticate func(bearer string) (pid, name string, err error)
	// Battle answers a relayed /battle/ call whose host, match and player ids
	// have been checked; pid parameters are permanent ids by then.
	Battle   func(ref OrderRef, path, rawQuery string) (status int, contentType string, body []byte)
	ClientIP func(*http.Request) string
	// Audit records something the server did to a host by itself.
	Audit  func(action, target string, details any)
	Notify func(text string)
	Geo    Geo
	Log    logrus.FieldLogger
}

const (
	pollWait     = 10 * time.Second // below the HTTP server's 15 s write timeout
	connectedFor = 25 * time.Second // since the last poll
	// GUESS: after this long without a poll the host's matches count as lost.
	goneAfter   = 90 * time.Second
	orderGrace  = 25 * time.Second // a new order may be missing from a poll
	startWait   = 8 * time.Second  // for the host to report a start
	pingEvery   = time.Minute
	probeEvery  = 10 * time.Minute
	probeFresh  = 25 * time.Minute
	coolDown    = 2 * time.Minute
	relayAfter  = 10 * time.Minute // late results after a match ended
	orderMaxAge = 60 * time.Minute
)

type presence struct {
	lastSeen   time.Time
	limit      int
	canStart   bool
	cpuUsed    float64
	memFreeMB  int64
	running    map[string]RunningMatch
	queue      []Order
	wake       chan struct{}
	pingNonce  string
	pingSent   time.Time
	lastPing   time.Time
	rtts       []float64
	lastProbe  time.Time
	probeID    string
	probeNonce string
	probePorts []int
	results    map[string]chan OrderResult
	coolUntil  time.Time
}

type Manager struct {
	cfg     Config
	started time.Time
	now     func() time.Time

	mu      sync.Mutex
	hosts   map[string]*presence            // by host id
	nonces  map[string]map[string]time.Time // by host key
	enrolls map[string][]time.Time          // by address

	manifestMu   sync.Mutex
	manifestAt   time.Time
	manifestRaw  []byte
	manifestSum  string
	manifestInfo Manifest
}

func New(cfg Config) *Manager {
	if cfg.Audit == nil {
		cfg.Audit = func(string, string, any) {}
	}
	if cfg.Notify == nil {
		cfg.Notify = func(string) {}
	}
	if cfg.Log == nil {
		cfg.Log = logrus.StandardLogger()
	}
	return &Manager{cfg: cfg, started: time.Now(), now: time.Now,
		hosts: map[string]*presence{}, nonces: map[string]map[string]time.Time{}, enrolls: map[string][]time.Time{}}
}

// presenceLocked returns the host's live state, making it if needed. m.mu held.
func (m *Manager) presenceLocked(id string) *presence {
	p := m.hosts[id]
	if p == nil {
		p = &presence{wake: make(chan struct{}, 1), running: map[string]RunningMatch{}, results: map[string]chan OrderResult{}}
		m.hosts[id] = p
	}
	return p
}

func (m *Manager) queueLocked(p *presence, o Order) {
	p.queue = append(p.queue, o)
	select {
	case p.wake <- struct{}{}:
	default:
	}
}

// Live is a host's state right now, for the dashboard.
type Live struct {
	Connected bool    `json:"connected"`
	Limit     int     `json:"limit"`
	CanStart  bool    `json:"can_start"`
	Running   int     `json:"running"`
	CPUUsed   float64 `json:"cpu_used"`
	MemFreeMB int64   `json:"mem_free_mb"`
}

func (m *Manager) Live(id string) Live {
	m.mu.Lock()
	defer m.mu.Unlock()
	p := m.hosts[id]
	if p == nil {
		return Live{}
	}
	return Live{Connected: m.now().Sub(p.lastSeen) < connectedFor, Limit: p.limit, CanStart: p.canStart,
		Running: len(p.running), CPUUsed: p.cpuUsed, MemFreeMB: p.memFreeMB}
}

// FilesDigest names the published file list; "" when none is published.
func (m *Manager) FilesDigest() string {
	_, sum, _, err := m.manifest()
	if err != nil {
		return ""
	}
	return sum
}

// manifest reads FilesDir/manifest.json, again when it changes.
func (m *Manager) manifest() ([]byte, string, Manifest, error) {
	m.manifestMu.Lock()
	defer m.manifestMu.Unlock()
	path := filepath.Join(m.cfg.FilesDir, "manifest.json")
	st, err := os.Stat(path)
	if err != nil {
		return nil, "", Manifest{}, errors.New("no file list is published")
	}
	if m.manifestRaw == nil || !st.ModTime().Equal(m.manifestAt) {
		raw, err := os.ReadFile(path)
		if err != nil {
			return nil, "", Manifest{}, err
		}
		parsed, sum, err := parseManifest(raw)
		if err != nil {
			return nil, "", Manifest{}, err
		}
		m.manifestRaw, m.manifestSum, m.manifestInfo, m.manifestAt = raw, sum, parsed, st.ModTime()
	}
	return m.manifestRaw, m.manifestSum, m.manifestInfo, nil
}

// filesOK: the host compared its files with the published list and they match.
func (m *Manager) filesOK(i Info) bool {
	_, sum, mf, err := m.manifest()
	if err != nil {
		return false
	}
	f := i.Files
	return f.ManifestSHA == sum && f.ModSHA == mf.ModSHA256 && f.Total == len(mf.Files) && f.Missing == 0 && f.Changed == 0
}

func decodeKey(s string) ([]byte, error) {
	raw, err := base64.StdEncoding.DecodeString(s)
	if err != nil || len(raw) != 32 {
		return nil, errors.New("bad key")
	}
	return raw, nil
}

func decodeBase64(s string) ([]byte, error) { return base64.StdEncoding.DecodeString(s) }

// FilesOK: the files a host reported match the published list.
func (m *Manager) FilesOK(i Info) bool { return m.filesOK(i) }
