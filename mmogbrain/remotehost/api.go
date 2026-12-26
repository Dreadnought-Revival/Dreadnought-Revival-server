package remotehost

// The agent API under /hostagent/. Every request is signed with the host's key
// (proto.go): time within signWindow, a nonce used once, nothing older than
// this server's start (the nonces of a restart are gone). Enrolment adds the
// owner's sign-in token.

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"github.com/gorilla/mux"
)

const (
	signWindow = 2 * time.Minute
	maxBody    = 32 << 10

	// Limits on open requests. GUESS: the numbers.
	maxPendingPerIP = 3
	maxPending      = 50
	maxHostsPerUser = 5
	enrollsPerHour  = 6
	// A host's own requests in one signature window; one host cannot use up
	// another's.
	maxNoncesPerKey = 2000
)

// Register adds the agent API to the router.
func (m *Manager) Register(r *mux.Router) {
	post := func(name string, h func(http.ResponseWriter, *http.Request, []byte, Host)) {
		r.HandleFunc(APIPrefix+name, m.hostRoute(h)).Methods(http.MethodPost)
	}
	r.HandleFunc(APIPrefix+"enroll", m.enroll).Methods(http.MethodPost)
	post("info", m.info)
	post("poll", m.poll)
	post("pong", m.pong)
	post("probe", m.probe)
	post("order", m.orderResult)
	post("battle", m.battle)
	r.HandleFunc(APIPrefix+"manifest", m.hostRoute(m.serveManifest)).Methods(http.MethodGet)
	r.HandleFunc(APIPrefix+"mod", m.hostRoute(m.serveMod)).Methods(http.MethodGet)
}

func reply(w http.ResponseWriter, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	_ = json.NewEncoder(w).Encode(v)
}

func refuse(w http.ResponseWriter, status int, msg string) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(map[string]string{"error": msg})
}

var errSignature = errors.New("bad signature")

// verify checks a request's signature and returns the body and the key.
func (m *Manager) verify(w http.ResponseWriter, r *http.Request) (body []byte, key string, err error) {
	body, err = io.ReadAll(http.MaxBytesReader(w, r.Body, maxBody))
	if err != nil {
		return nil, "", errors.New("request too large")
	}
	key = r.Header.Get(HeaderKey)
	pub, err := decodeKey(key)
	if err != nil {
		return nil, "", errSignature
	}
	ts, nonce := r.Header.Get(HeaderTime), r.Header.Get(HeaderNonce)
	unix, err := strconv.ParseInt(ts, 10, 64)
	if err != nil || len(nonce) != 32 {
		return nil, "", errSignature
	}
	sig, ok := decodeSig(r.Header.Get(HeaderSig))
	if !ok || !ed25519.Verify(pub, SigningString(r.Method, r.URL.RequestURI(), ts, nonce, body), sig) {
		return nil, "", errSignature
	}
	now, at := m.now(), time.Unix(unix, 0)
	if at.Before(now.Add(-signWindow)) || at.After(now.Add(signWindow)) || unix < m.started.Unix() {
		return nil, "", errors.New("the request's time is off; check the clock")
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	seen := m.nonces[key]
	if seen == nil {
		seen = map[string]time.Time{}
		m.nonces[key] = seen
	}
	if _, used := seen[nonce]; used {
		return nil, "", errors.New("request already used")
	}
	if len(seen) >= maxNoncesPerKey {
		forgetNonces(seen, now)
		if len(seen) >= maxNoncesPerKey {
			return nil, "", errors.New("too many requests")
		}
	}
	seen[nonce] = at.Add(signWindow + time.Second)
	return body, key, nil
}

// SweepNonces forgets nonces whose time window has passed.
func (m *Manager) SweepNonces() {
	now := m.now()
	m.mu.Lock()
	defer m.mu.Unlock()
	for key, seen := range m.nonces {
		if forgetNonces(seen, now); len(seen) == 0 {
			delete(m.nonces, key)
		}
	}
}

func forgetNonces(seen map[string]time.Time, now time.Time) {
	for nonce, until := range seen {
		if now.After(until) {
			delete(seen, nonce)
		}
	}
}

// hostRoute lets through signed requests of a known host that is neither
// refused nor blocked (poll tells those their state).
func (m *Manager) hostRoute(h func(http.ResponseWriter, *http.Request, []byte, Host)) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		db := m.cfg.DB()
		if db == nil {
			refuse(w, http.StatusServiceUnavailable, "no database")
			return
		}
		// An unknown key is turned away before anything is kept for it.
		host, err := getByKey(db, r.Header.Get(HeaderKey))
		if errors.Is(err, ErrNoHost) {
			refuse(w, http.StatusForbidden, "unknown host")
			return
		}
		if err != nil {
			refuse(w, http.StatusInternalServerError, "database")
			return
		}
		body, _, err := m.verify(w, r)
		if err != nil {
			refuse(w, http.StatusUnauthorized, err.Error())
			return
		}
		if (host.State == StateRefused || host.State == StateBlocked) && r.URL.Path != APIPrefix+"poll" {
			refuse(w, http.StatusForbidden, "this host is "+host.State)
			return
		}
		h(w, r, body, host)
	}
}

// enroll registers a host's key for its owner: state pending until the
// operator decides.
func (m *Manager) enroll(w http.ResponseWriter, r *http.Request) {
	ip := m.cfg.ClientIP(r)
	if !m.allowEnroll(ip) {
		refuse(w, http.StatusTooManyRequests, "too many requests from this address; try later")
		return
	}
	body, key, err := m.verify(w, r)
	if err != nil {
		refuse(w, http.StatusUnauthorized, err.Error())
		return
	}
	token, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	if !ok || len(token) > 4096 {
		refuse(w, http.StatusUnauthorized, "sign in to your player account")
		return
	}
	pid, name, err := m.cfg.Authenticate(token)
	if err != nil || pid == "" {
		refuse(w, http.StatusUnauthorized, "the account could not be verified")
		return
	}
	var info Info
	if err := json.Unmarshal(body, &info); err != nil {
		refuse(w, http.StatusBadRequest, "bad request")
		return
	}
	info = sanitizeInfo(info)
	infoJSON, _ := json.Marshal(info)
	db := m.cfg.DB()
	if db == nil {
		refuse(w, http.StatusServiceUnavailable, "no database")
		return
	}
	now := m.now()
	ExpireRequests(db, now)
	count := func(where string, args ...any) int {
		var n int
		if err := db.QueryRow(`SELECT COUNT(*) FROM match_hosts WHERE `+where, args...).Scan(&n); err != nil {
			return 1 << 30 // unreadable: allow nothing
		}
		return n
	}
	if count("owner=? AND state='blocked'", pid) > 0 {
		refuse(w, http.StatusForbidden, "this account may not run hosts")
		return
	}
	host, err := getByKey(db, key)
	exists := err == nil
	if err != nil && !errors.Is(err, ErrNoHost) {
		refuse(w, http.StatusInternalServerError, "database")
		return
	}
	pub, _ := decodeKey(key)
	done := func(id, state string) { reply(w, EnrollReply{HostID: id, Code: ShortCode(pub), State: state}) }
	if exists {
		switch {
		case host.Owner != pid:
			refuse(w, http.StatusForbidden, "this host key belongs to another account")
			return
		case host.State == StateBlocked:
			refuse(w, http.StatusForbidden, "this host is blocked")
			return
		case host.State != StateRefused:
			done(host.ID, host.State)
			return
		}
	}
	switch {
	case count("owner=? AND state='pending'", pid) > 0:
		refuse(w, http.StatusConflict, "your account already has a request waiting")
		return
	case count("ip=? AND state='pending'", ip) >= maxPendingPerIP, count("state='pending'") >= maxPending:
		refuse(w, http.StatusTooManyRequests, "too many requests are waiting; try later")
		return
	case !exists && count("owner=?", pid) >= maxHostsPerUser:
		refuse(w, http.StatusForbidden, "your account has as many hosts as it may have")
		return
	}
	country, provider := m.cfg.Geo.Lookup(ip)
	id := host.ID
	if exists {
		_, err = db.Exec(`UPDATE match_hosts SET state='pending', requested_at=?, decided_at='', decided_by='', note='',
			owner_name=?, info=?, ip=?, country=?, provider=? WHERE id=?`, stamp(now), clean(name, 60), string(infoJSON), ip, country, provider, id)
	} else {
		id = randomHex(8)
		_, err = db.Exec(`INSERT INTO match_hosts(id,pubkey,owner,owner_name,state,info,ip,country,provider,requested_at)
			VALUES(?,?,?,?,'pending',?,?,?,?,?)`, id, key, pid, clean(name, 60), string(infoJSON), ip, country, provider, stamp(now))
	}
	if err != nil {
		m.cfg.Log.WithError(err).Error("match hosts: request not saved")
		refuse(w, http.StatusInternalServerError, "database")
		return
	}
	m.cfg.Audit("host request", id, map[string]any{"owner": pid, "code": ShortCode(pub), "from": ip})
	m.cfg.Notify("New match host request from " + clean(name, 60) + " (" + country + "): code " + ShortCode(pub) +
		", " + hardware(info) + ". Open the dashboard, page Match hosts.")
	done(id, StatePending)
}

func (m *Manager) allowEnroll(ip string) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	now := m.now()
	var kept []time.Time
	for _, t := range m.enrolls[ip] {
		if now.Sub(t) < time.Hour {
			kept = append(kept, t)
		}
	}
	if len(kept) >= enrollsPerHour {
		m.enrolls[ip] = kept
		return false
	}
	if len(m.enrolls) > 10000 {
		m.enrolls = map[string][]time.Time{}
	}
	m.enrolls[ip] = append(kept, now)
	return true
}

// info stores what the host says about itself and notices changes: an approved
// host whose game files differ is paused until the operator confirms; changed
// hardware is only reported.
func (m *Manager) info(w http.ResponseWriter, r *http.Request, body []byte, host Host) {
	var info Info
	if err := json.Unmarshal(body, &info); err != nil {
		refuse(w, http.StatusBadRequest, "bad request")
		return
	}
	info = sanitizeInfo(info)
	raw, _ := json.Marshal(info)
	db := m.cfg.DB()
	if _, err := db.Exec(`UPDATE match_hosts SET info=? WHERE id=?`, string(raw), host.ID); err != nil {
		refuse(w, http.StatusInternalServerError, "database")
		return
	}
	if host.State == StateTrial || host.State == StateTrusted {
		if hw := hardware(info); host.ApprovedHW != "" && hw != host.ApprovedHW && !strings.Contains(host.Changed, hw) {
			note := "hardware changed: was " + host.ApprovedHW + ", now " + hw
			_, _ = db.Exec(`UPDATE match_hosts SET changed=? WHERE id=?`, note, host.ID)
			m.cfg.Audit("host hardware changed", host.ID, map[string]any{"from": host.ApprovedHW, "to": hw})
			m.cfg.Notify("Match host of " + host.OwnerName + ": " + note)
		}
		// The same file list but other files is a change on the host; a newly
		// published list is not.
		sameList := info.Files.ManifestSHA != "" && info.Files.ManifestSHA == m.FilesDigest()
		if sameList && !m.filesOK(info) {
			m.pause(host, "game files differ from the published list")
		}
	}
	reply(w, map[string]bool{"ok": true})
}

// pause stops new matches until the operator confirms.
func (m *Manager) pause(host Host, why string) {
	db := m.cfg.DB()
	res, err := db.Exec(`UPDATE match_hosts SET state='paused', paused_from=state, pause_reason=?
		WHERE id=? AND state IN ('trial','trusted')`, why, host.ID)
	if err != nil {
		return
	}
	if n, _ := res.RowsAffected(); n == 0 {
		return
	}
	m.cfg.Audit("host paused by the server", host.ID, map[string]any{"reason": why})
	m.cfg.Notify("Match host of " + host.OwnerName + " (" + host.Country + ") paused: " + why + ". Confirm it on the dashboard.")
}

// poll is the host's long poll: it reports what runs and receives orders.
func (m *Manager) poll(w http.ResponseWriter, r *http.Request, body []byte, host Host) {
	var req PollRequest
	if err := json.Unmarshal(body, &req); err != nil || len(req.Running) > 128 {
		refuse(w, http.StatusBadRequest, "bad request")
		return
	}
	db := m.cfg.DB()
	now := m.now()
	ip := m.cfg.ClientIP(r)
	if ip != host.IP {
		country, provider := m.cfg.Geo.Lookup(ip)
		_, _ = db.Exec(`UPDATE match_hosts SET ip=?, country=?, provider=?, udp_ok=0, measured_at='' WHERE id=?`, ip, country, provider, host.ID)
	}
	// Also without a change in this request: approve keeps the address the
	// operator saw.
	if (host.State == StateTrial || host.State == StateTrusted) && host.ApprovedIP != "" && ip != host.ApprovedIP {
		m.pause(host, "it connects from another address")
		host.State = StatePaused
	}
	_, _ = db.Exec(`UPDATE match_hosts SET last_seen=? WHERE id=?`, stamp(now), host.ID)

	// Only orders that are this host's and open count as running.
	open := m.openOrders(host.ID)
	running := map[string]RunningMatch{}
	var strays []string
	for _, rm := range req.Running {
		if o, ok := open[rm.OrderID]; ok {
			running[rm.OrderID] = rm
			if rm.Ready && !o.ready {
				_, _ = db.Exec(`UPDATE match_host_orders SET ready=1 WHERE order_id=?`, rm.OrderID)
			}
		} else if orderIDPattern.MatchString(rm.OrderID) {
			strays = append(strays, rm.OrderID) // ended or stopped here: stop there
		}
	}

	active := host.State != StateRefused && host.State != StateBlocked
	m.mu.Lock()
	p := m.presenceLocked(host.ID)
	if ip != host.IP {
		p.lastProbe, p.lastPing, p.rtts = time.Time{}, time.Time{}, nil
	}
	p.lastSeen, p.limit, p.canStart = now, int(bounded(int64(req.Limit), 500)), req.CanStart
	p.cpuUsed, p.memFreeMB, p.running = boundedF(req.CPUUsed, 1024), bounded(req.MemFree, 1<<26), running
	for _, id := range strays {
		m.queueLocked(p, Order{Type: OrderStop, ID: id})
	}
	if active {
		if now.Sub(p.lastPing) >= pingEvery {
			p.lastPing, p.pingNonce, p.pingSent = now, PingNonce(16), time.Time{}
			m.queueLocked(p, Order{Type: OrderPing, ID: p.pingNonce})
		}
		if now.Sub(p.lastProbe) >= probeEvery && host.Info.PortStart > 0 {
			p.lastProbe, p.probeID, p.probeNonce = now, PingNonce(8), PingNonce(16)
			p.probePorts = probePorts(host.Info.PortStart, host.Info.PortEnd)
			m.queueLocked(p, Order{Type: OrderProbe, ID: p.probeID, Nonce: p.probeNonce, Ports: p.probePorts})
		}
	}
	wake := p.wake
	waiting := len(p.queue) == 0
	m.mu.Unlock()

	if waiting {
		select {
		case <-wake:
		case <-time.After(pollWait):
		case <-r.Context().Done():
			return
		}
	}

	m.mu.Lock()
	orders := p.queue
	p.queue = nil
	for _, o := range orders {
		if o.Type == OrderPing && o.ID == p.pingNonce {
			p.pingSent = m.now()
		}
	}
	m.mu.Unlock()
	if orders == nil {
		orders = []Order{}
	}
	reply(w, PollReply{State: host.State, Orders: orders, ManifestSHA: m.FilesDigest()})
}

// pong closes the round trip started by a ping order.
func (m *Manager) pong(w http.ResponseWriter, r *http.Request, body []byte, host Host) {
	var req PongRequest
	_ = json.Unmarshal(body, &req)
	now := m.now()
	m.mu.Lock()
	p := m.presenceLocked(host.ID)
	ok := req.Nonce != "" && req.Nonce == p.pingNonce && !p.pingSent.IsZero()
	var avg float64
	if ok {
		p.rtts = append(p.rtts, float64(now.Sub(p.pingSent).Microseconds())/1000)
		if len(p.rtts) > 10 {
			p.rtts = p.rtts[1:]
		}
		p.pingNonce = ""
		for _, v := range p.rtts {
			avg += v / float64(len(p.rtts))
		}
	}
	m.mu.Unlock()
	if ok {
		_, _ = m.cfg.DB().Exec(`UPDATE match_hosts SET rtt_ms=? WHERE id=?`, avg, host.ID)
	}
	reply(w, map[string]bool{"ok": ok})
}

func (m *Manager) orderResult(w http.ResponseWriter, r *http.Request, body []byte, host Host) {
	var req OrderResult
	if err := json.Unmarshal(body, &req); err != nil {
		refuse(w, http.StatusBadRequest, "bad request")
		return
	}
	req.Error = clean(req.Error, 300)
	m.mu.Lock()
	p := m.presenceLocked(host.ID)
	ch := p.results[req.OrderID]
	delete(p.results, req.OrderID)
	m.mu.Unlock()
	if ch != nil {
		ch <- req // buffered
	}
	reply(w, map[string]bool{"ok": true})
}

func (m *Manager) serveManifest(w http.ResponseWriter, _ *http.Request, _ []byte, _ Host) {
	raw, _, _, err := m.manifest()
	if err != nil {
		refuse(w, http.StatusNotFound, err.Error())
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_, _ = w.Write(raw)
}

func (m *Manager) serveMod(w http.ResponseWriter, _ *http.Request, _ []byte, _ Host) {
	raw, err := os.ReadFile(filepath.Join(m.cfg.FilesDir, "wer.dll"))
	if err != nil {
		refuse(w, http.StatusNotFound, "no mod DLL is published")
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(raw)
}

func decodeSig(s string) ([]byte, bool) {
	raw, err := decodeBase64(s)
	return raw, err == nil && len(raw) == ed25519.SignatureSize
}

func randomHex(n int) string {
	b := make([]byte, n)
	_, _ = rand.Read(b)
	return hex.EncodeToString(b)
}
