package remotehost

import (
	"crypto/ed25519"
	"crypto/rand"
	"database/sql"
	"encoding/base64"
	"encoding/json"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	mmogdb "github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/db"
	"github.com/gorilla/mux"
	"github.com/sirupsen/logrus"
)

const (
	owner   = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	player1 = "11111111111111111111111111111111"
	player2 = "22222222222222222222222222222222"
)

type testServer struct {
	t      *testing.T
	m      *Manager
	db     *sql.DB
	router *mux.Router
	calls  []string // path?query the Battle callback saw
}

func newTestServer(t *testing.T) *testServer {
	t.Helper()
	database, err := mmogdb.Open(t.TempDir() + "/mmog.db")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = database.Close() })
	s := &testServer{t: t, db: database, router: mux.NewRouter()}
	log := logrus.New()
	log.SetLevel(logrus.PanicLevel)
	s.m = New(Config{
		DB:       func() *sql.DB { return database },
		FilesDir: t.TempDir(),
		Authenticate: func(token string) (string, string, error) {
			if token == "owner-token" {
				return owner, "Owner", nil
			}
			return "", "", http.ErrNoCookie
		},
		Battle: func(_ OrderRef, path, query string) (int, string, []byte) {
			s.calls = append(s.calls, path+"?"+query)
			return 200, "text/plain", []byte("pid=" + player1)
		},
		ClientIP: func(r *http.Request) string { h, _, _ := net.SplitHostPort(r.RemoteAddr); return h },
		Geo:      NewGeo("", ""),
		Log:      log,
	})
	s.m.Register(s.router)
	return s
}

type testHost struct {
	s    *testServer
	key  ed25519.PrivateKey
	addr string
	id   string
}

func (s *testServer) newHost() *testHost {
	_, key, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		s.t.Fatal(err)
	}
	return &testHost{s: s, key: key, addr: "127.0.0.1:4000"}
}

// sign builds the headers as the agent does (dn-dedicated internal/agent).
func (h *testHost) sign(method, path string, body []byte, at time.Time, nonce string) http.Header {
	ts := strconv.FormatInt(at.Unix(), 10)
	header := http.Header{}
	header.Set(HeaderKey, base64.StdEncoding.EncodeToString(h.key.Public().(ed25519.PublicKey)))
	header.Set(HeaderTime, ts)
	header.Set(HeaderNonce, nonce)
	header.Set(HeaderSig, base64.StdEncoding.EncodeToString(ed25519.Sign(h.key, SigningString(method, path, ts, nonce, body))))
	return header
}

func (h *testHost) send(method, name string, body []byte, header http.Header) *httptest.ResponseRecorder {
	req := httptest.NewRequest(method, APIPrefix+name, strings.NewReader(string(body)))
	req.RemoteAddr = h.addr
	for k, v := range header {
		req.Header[k] = v
	}
	w := httptest.NewRecorder()
	h.s.router.ServeHTTP(w, req)
	return w
}

func (h *testHost) post(name string, v any) *httptest.ResponseRecorder {
	body, _ := json.Marshal(v)
	return h.send(http.MethodPost, name, body, h.sign(http.MethodPost, APIPrefix+name, body, time.Now(), randomHex(16)))
}

func (h *testHost) enroll(info Info, token string) *httptest.ResponseRecorder {
	body, _ := json.Marshal(info)
	header := h.sign(http.MethodPost, APIPrefix+"enroll", body, time.Now(), randomHex(16))
	if token != "" {
		header.Set("Authorization", "Bearer "+token)
	}
	w := h.send(http.MethodPost, "enroll", body, header)
	var reply EnrollReply
	if json.Unmarshal(w.Body.Bytes(), &reply) == nil && reply.HostID != "" {
		h.id = reply.HostID
	}
	return w
}

func want(t *testing.T, w *httptest.ResponseRecorder, status int, what string) {
	t.Helper()
	if w.Code != status {
		t.Fatalf("%s: status %d, want %d (%s)", what, w.Code, status, w.Body.String())
	}
}

func TestEnrollAndSignatures(t *testing.T) {
	s := newTestServer(t)
	h := s.newHost()
	want(t, h.enroll(Info{}, ""), 401, "no sign-in")
	want(t, h.enroll(Info{}, "someone else"), 401, "bad sign-in")
	s.m.enrolls = map[string][]time.Time{}
	want(t, h.enroll(Info{Machine: MachineInfo{CPUModel: "x<script>\x07" + strings.Repeat("y", 500)}}, "owner-token"), 200, "request")
	host, err := Get(s.db, h.id)
	if err != nil || host.State != StatePending || host.Owner != owner {
		t.Fatalf("host %+v %v", host, err)
	}
	if n := len(host.Info.Machine.CPUModel); n > 100 || strings.ContainsRune(host.Info.Machine.CPUModel, 7) {
		t.Fatalf("machine text not bounded: %d bytes", n)
	}
	if OpenRequests(s.db) != 1 {
		t.Fatal("open request not counted")
	}
	want(t, h.enroll(Info{}, "owner-token"), 200, "same key again")
	want(t, s.newHost().enroll(Info{}, "owner-token"), 409, "second open request of the account")

	body := []byte(`{}`)
	header := h.sign("POST", APIPrefix+"poll", body, time.Now(), strings.Repeat("1", 32))
	want(t, h.send("POST", "info", body, header), 401, "signature of another path")
	want(t, h.send("POST", "poll", []byte(`{"limit":9}`), header), 401, "other body")
	want(t, h.send("POST", "info", body, h.sign("POST", APIPrefix+"info", body, time.Now().Add(-time.Hour), strings.Repeat("2", 32))), 401, "old time stamp")
	ok := h.sign("POST", APIPrefix+"info", body, time.Now(), strings.Repeat("3", 32))
	want(t, h.send("POST", "info", body, ok), 200, "signed")
	want(t, h.send("POST", "info", body, ok), 401, "replayed")

	stranger := s.newHost()
	want(t, stranger.post("poll", PollRequest{}), 403, "a key that never asked")

	// A pending host gets nothing about matches or players.
	want(t, h.post("battle", BattleRequest{OrderID: "order-00000001", Path: "/battle/tune"}), 403, "pending host")

	if _, err := s.db.Exec(`UPDATE match_hosts SET requested_at=? WHERE id=?`, stamp(time.Now().Add(-RequestTTL-time.Hour)), h.id); err != nil {
		t.Fatal(err)
	}
	ExpireRequests(s.db, time.Now())
	if host, _ = Get(s.db, h.id); host.State != StateRefused {
		t.Fatalf("expired request is %s", host.State)
	}
	want(t, h.post("info", Info{}), 403, "refused host")
}

func TestStateChanges(t *testing.T) {
	for _, c := range []struct{ from, paused, action, to string }{
		{StatePending, "", ActionApprove, StateTrial},
		{StatePending, "", ActionTrust, StateTrusted},
		{StateTrial, "", ActionTrust, StateTrusted},
		{StateTrusted, "", ActionTrial, StateTrial},
		{StateTrusted, "", ActionPause, StatePaused},
		{StatePaused, StateTrusted, ActionResume, StateTrusted},
		{StatePaused, StateTrial, ActionResume, StateTrial},
		{StatePaused, "", ActionRefuse, StateRefused},
		{StateRefused, "", ActionBlock, StateBlocked},
		{StateBlocked, "", ActionUnblock, StateRefused},
		{StateRefused, "", ActionApprove, ""},
		{StateBlocked, "", ActionApprove, ""},
		{StatePending, "", ActionPause, ""},
		{StatePending, "", ActionResume, ""},
		{StateTrial, "", "delete", ""},
	} {
		got, err := NextState(c.from, c.paused, c.action)
		if got != c.to || (err == nil) != (c.to != "") {
			t.Errorf("%s %s: %q %v, want %q", c.from, c.action, got, err, c.to)
		}
	}
}

func TestEligibleAndScore(t *testing.T) {
	good := Candidate{HostID: "h", Owner: owner, State: StateTrusted, Connected: true, CanStart: true,
		FilesOK: true, SelfTestOK: true, Reachable: true, AgentLimit: 8}
	two := MatchSpec{Players: []string{player1, player2}}
	if why := eligible(good, two); why != "" {
		t.Fatalf("good host refused: %s", why)
	}
	for name, change := range map[string]func(*Candidate){
		"pending":      func(c *Candidate) { c.State = StatePending },
		"paused":       func(c *Candidate) { c.State = StatePaused },
		"draining":     func(c *Candidate) { c.Draining = true },
		"gone":         func(c *Candidate) { c.Connected = false },
		"files":        func(c *Candidate) { c.FilesOK = false },
		"self-test":    func(c *Candidate) { c.SelfTestOK = false },
		"unreachable":  func(c *Candidate) { c.Reachable = false },
		"cooling":      func(c *Candidate) { c.CoolingDown = true },
		"full":         func(c *Candidate) { c.Running = 8 },
		"no slot":      func(c *Candidate) { c.CanStart = false },
		"at its limit": func(c *Candidate) { c.Limit, c.Running = 1, 1 },
		"trial full":   func(c *Candidate) { c.State, c.Running = StateTrial, TrialLimit },
		"owner plays":  func(c *Candidate) { c.Owner = player2 },
	} {
		c := good
		change(&c)
		if eligible(c, two) == "" {
			t.Errorf("%s: host taken", name)
		}
	}
	one := MatchSpec{Players: []string{player1}}
	if eligible(good, one) == "" {
		t.Error("one-player match on a community host")
	}
	operator := good
	operator.OperatorRun = true
	if why := eligible(operator, one); why != "" {
		t.Errorf("one-player match on an operator-run host: %s", why)
	}
	near, far := good, good
	near.RTTms, far.RTTms = 10, 200
	if Score(near, two.Players) <= Score(far, two.Players) {
		t.Error("the nearer host does not rank higher")
	}
	near.PlayerPing = map[string]float64{player1: 150, player2: 150}
	far.PlayerPing = map[string]float64{player1: 30, player2: 30}
	if Score(far, two.Players) <= Score(near, two.Players) {
		t.Error("players' ping does not decide")
	}
}

// ready makes an approved host that Place may choose.
func (s *testServer) ready(state string) *testHost {
	t := s.t
	t.Helper()
	manifest := Manifest{ModSHA256: strings.Repeat("a", 64), Files: []ManifestFile{{Path: "DreadGame/x", Size: 1, SHA256: strings.Repeat("b", 64)}}}
	raw, _ := json.Marshal(manifest)
	if err := os.WriteFile(filepath.Join(s.m.cfg.FilesDir, "manifest.json"), raw, 0o600); err != nil {
		t.Fatal(err)
	}
	h := s.newHost()
	info := Info{Protocol: ProtocolVersion, PortStart: 7800, PortEnd: 7801, SelfTest: SelfTest{OK: true},
		Files: FilesInfo{ManifestSHA: s.m.FilesDigest(), ModSHA: manifest.ModSHA256, Total: 1}}
	want(t, h.enroll(info, "owner-token"), 200, "request")
	if _, err := s.db.Exec(`UPDATE match_hosts SET state=?, udp_ok=1, measured_at=?, ip='127.0.0.1' WHERE id=?`, state, stamp(time.Now()), h.id); err != nil {
		t.Fatal(err)
	}
	s.m.mu.Lock()
	p := s.m.presenceLocked(h.id)
	p.lastSeen, p.canStart, p.limit = time.Now(), true, 4
	s.m.mu.Unlock()
	return h
}

// answer replies to the next start order as the host would.
func (s *testServer) answer(h *testHost, ok bool) {
	go func() {
		for range 500 {
			time.Sleep(10 * time.Millisecond)
			s.m.mu.Lock()
			p := s.m.hosts[h.id]
			var id string
			for _, o := range p.queue {
				if o.Type == OrderStart {
					id = o.ID
				}
			}
			ch := p.results[id]
			if ch != nil {
				p.queue = nil
				delete(p.results, id)
			}
			s.m.mu.Unlock()
			if ch != nil {
				ch <- OrderResult{OrderID: id, OK: ok}
				return
			}
		}
	}()
}

func TestPlaceAndRelay(t *testing.T) {
	s := newTestServer(t)
	spec := MatchSpec{Mode: "TDM", Map: "Highlands", Players: []string{player1, player2}}
	if _, ok := s.m.Place(spec); ok {
		t.Fatal("placed with no host")
	}
	h := s.ready(StateTrial)
	other := s.ready(StateTrusted)
	s.db.Exec(`UPDATE match_hosts SET state='paused' WHERE id=?`, other.id)

	s.answer(h, true)
	p, ok := s.m.Place(spec)
	if !ok || p.HostID != h.id || p.Port != 7800 || !p.Trial {
		t.Fatalf("placement %+v %v", p, ok)
	}
	orderID := strings.TrimPrefix(p.InstanceID, InstancePrefix)
	alias := AliasFor(s.db, p.MatchID, player1)
	if len(alias) != 32 || alias == player1 || alias == AliasFor(s.db, p.MatchID, player2) {
		t.Fatalf("alias %q", alias)
	}

	call := func(h *testHost, order, path, query string) *httptest.ResponseRecorder {
		return h.post("battle", BattleRequest{OrderID: order, Path: path, Query: query})
	}
	good := "match=" + p.MatchID + "&pid=" + alias
	w := call(h, orderID, "/battle/result", good)
	want(t, w, 200, "the match's own host")
	if got := s.calls[len(s.calls)-1]; !strings.Contains(got, "pid="+player1) {
		t.Errorf("handler saw %s", got)
	}
	if w.Body.String() != "pid="+alias {
		t.Errorf("permanent id in the answer: %s", w.Body.String())
	}
	n := len(s.calls)
	want(t, call(h, orderID, "/battle/result", "match="+p.MatchID+"&pid="+player1), 403, "a permanent id")
	want(t, call(h, orderID, "/battle/result", "match=other-match&pid="+alias), 403, "another match")
	want(t, call(h, "order-99999999", "/battle/result", good), 403, "no such order")
	want(t, call(h, orderID, "/admin/api/players", ""), 400, "another path")
	s.db.Exec(`UPDATE match_hosts SET state='trusted' WHERE id=?`, other.id)
	want(t, call(other, orderID, "/battle/result", good), 403, "another host")
	if len(s.calls) != n {
		t.Errorf("a refused call reached the handler: %v", s.calls[n:])
	}

	// Not listed by the host after the grace period: gone.
	if known, _, _ := s.m.State(p.InstanceID); known {
		t.Error("a new order is already judged")
	}
	s.m.mu.Lock()
	s.m.hosts[h.id].running[orderID] = RunningMatch{OrderID: orderID, Ready: true}
	s.m.mu.Unlock()
	if known, ready, running := s.m.State(p.InstanceID); !known || !ready || !running {
		t.Error("a listed match is not running")
	}
	s.m.mu.Lock()
	s.m.hosts[h.id].lastSeen = time.Now().Add(-goneAfter - time.Second)
	s.m.started = time.Now().Add(-time.Hour)
	s.m.mu.Unlock()
	if known, _, running := s.m.State(p.InstanceID); !known || running {
		t.Error("a lost host's match still runs")
	}
}

func TestPlaceFailureCoolsDown(t *testing.T) {
	s := newTestServer(t)
	h := s.ready(StateTrusted)
	spec := MatchSpec{Mode: "TDM", Map: "Highlands", Players: []string{player1, player2}}
	s.answer(h, false)
	if _, ok := s.m.Place(spec); ok {
		t.Fatal("a failed start counts as placed")
	}
	if _, ok := s.m.Place(spec); ok {
		t.Fatal("tried again at once")
	}
	if n := len(s.m.openOrders(h.id)); n != 0 {
		t.Fatalf("%d orders left open", n)
	}
}

func TestMovedHostIsPaused(t *testing.T) {
	s := newTestServer(t)
	h := s.ready(StateTrusted)
	s.db.Exec(`UPDATE match_hosts SET approved_ip='127.0.0.1' WHERE id=?`, h.id)
	h.addr = "127.0.0.2:4000"
	s.m.mu.Lock()
	s.m.presenceLocked(h.id).queue = []Order{{Type: OrderStop, ID: "x"}} // answer at once
	s.m.mu.Unlock()
	want(t, h.post("poll", PollRequest{}), 200, "poll")
	host, _ := Get(s.db, h.id)
	if host.State != StatePaused || host.PausedFrom != StateTrusted || host.UDPOK {
		t.Fatalf("host %s from %s, udp %v", host.State, host.PausedFrom, host.UDPOK)
	}
}

func TestUDPProbe(t *testing.T) {
	conn, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Skip(err)
	}
	defer conn.Close()
	go func() {
		buf := make([]byte, 128)
		for {
			n, from, err := conn.ReadFromUDP(buf)
			if err != nil {
				return
			}
			_, _ = conn.WriteToUDP(buf[:n], from)
		}
	}()
	port := conn.LocalAddr().(*net.UDPAddr).Port
	res := udpProbe("127.0.0.1", []int{port}, "nonce")
	if !res.ok || res.lossPct != 0 {
		t.Fatalf("%+v", res)
	}
	if res = udpProbe("127.0.0.1", []int{port, 1}, "nonce"); res.ok || res.lossPct != 50 {
		t.Fatalf("one dead port: %+v", res)
	}
}
