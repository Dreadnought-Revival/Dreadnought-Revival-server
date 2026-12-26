package agent

// The agent's main loop: long-poll the server for orders, report what runs,
// reconnect with a growing pause. Battle servers are child processes and keep
// running while the connection is away.

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"

	"dn-dedicated/internal/api"
	"dn-dedicated/internal/gamedata"
	"dn-dedicated/internal/server"
)

// Version is the agent's version, reported to the server.
const Version = "0.1.0"

type hostedMatch struct {
	orderID string
	inst    *server.Instance
	relay   *relay
}

type agent struct {
	dir       string
	cfg       Config
	client    *Client
	out       io.Writer
	allowMock bool
	archive   string

	mgr *server.Manager

	mu          sync.Mutex
	matches     map[string]*hostedMatch // by order id
	files       FilesInfo
	manifestSHA string
	prepared    bool
	selfTest    SelfTest

	kick chan struct{} // something changed: report now
}

func (a *agent) logf(format string, args ...any) {
	fmt.Fprintf(a.out, time.Now().Format("15:04:05 ")+format+"\n", args...)
}

func newAgent(dir string, out io.Writer) (*agent, error) {
	cfg, err := LoadConfig(dir)
	if err != nil {
		return nil, err
	}
	key, err := loadKey(dir, false)
	if err != nil {
		return nil, err
	}
	ca, err := os.ReadFile(filepath.Join(dir, "ca.crt"))
	if err != nil {
		return nil, fmt.Errorf("server CA: %w", err)
	}
	client, err := NewClient(cfg, key, ca)
	if err != nil {
		return nil, err
	}
	if err := os.MkdirAll(filepath.Join(dir, "logs"), 0o700); err != nil {
		return nil, err
	}
	a := &agent{dir: dir, cfg: cfg, client: client, out: out, matches: map[string]*hostedMatch{}, kick: make(chan struct{}, 1)}
	if raw, err := os.ReadFile(filepath.Join(dir, "selftest.json")); err == nil {
		_ = json.Unmarshal(raw, &a.selfTest)
	}
	return a, nil
}

func (a *agent) info() Info {
	a.mu.Lock()
	defer a.mu.Unlock()
	return Info{
		AgentVersion: Version, Protocol: ProtocolVersion, WineVersion: WineName, Machine: machineInfo(a.dir),
		Files: a.files, SelfTest: a.selfTest, PortStart: a.cfg.PortStart, PortEnd: a.cfg.PortEnd, MaxMatches: a.cfg.MaxMatches,
	}
}

func (a *agent) sendInfo(ctx context.Context) error {
	return a.client.call(ctx, "info", a.info(), nil)
}

// syncFiles fetches the server's file list and mod DLL and compares the game
// folder with the list.
func (a *agent) syncFiles(ctx context.Context) (Manifest, error) {
	raw, err := a.client.get(ctx, "manifest")
	if err != nil {
		return Manifest{}, fmt.Errorf("file list: %w", err)
	}
	m, err := ParseManifest(raw)
	if err != nil {
		return m, err
	}
	mod := filepath.Join(a.dir, "mod", "wer.dll")
	if sum, err := fileSHA256(mod); err != nil || sum != m.ModSHA256 {
		dll, err := a.client.get(ctx, "mod")
		if err != nil {
			return m, fmt.Errorf("mod DLL: %w", err)
		}
		if got := ManifestDigest(dll); got != m.ModSHA256 {
			return m, errors.New("mod DLL does not have the checksum of the file list")
		}
		if err := os.MkdirAll(filepath.Dir(mod), 0o700); err != nil {
			return m, err
		}
		if err := os.WriteFile(mod, dll, 0o600); err != nil {
			return m, err
		}
	}
	root, err := GameRoot(a.cfg.GameDir)
	if err != nil {
		if !a.allowMock {
			return m, err
		}
		root = a.cfg.GameDir
	}
	files := CheckFiles(root, m, openHashCache(filepath.Join(a.dir, "hashcache.json")))
	files.ManifestSHA, files.ModSHA = ManifestDigest(raw), m.ModSHA256
	a.mu.Lock()
	a.files, a.manifestSHA = files, files.ManifestSHA
	a.mu.Unlock()
	return m, nil
}

// prepare makes everything a match needs ready: files, Wine, display, prefix
// and the folder of links.
func (a *agent) prepare(ctx context.Context) (stop func(), err error) {
	stop = func() {}
	m, err := a.syncFiles(ctx)
	if err != nil {
		return stop, err
	}
	if a.allowMock {
		a.mgr = a.newManager("", "none")
		a.prepared = true
		return stop, nil
	}
	a.mu.Lock()
	files := a.files
	a.mu.Unlock()
	if !files.OK() {
		return stop, fmt.Errorf("game files differ from the server's list (%d missing, %d changed: %v)", files.Missing, files.Changed, files.Examples)
	}
	if err := installWine(ctx, a.dir, a.archive, a.out); err != nil {
		return stop, err
	}
	setWineEnv(a.dir)
	stop, err = startDisplay(a.cfg.Display)
	if err != nil {
		return func() {}, err
	}
	if err := makePrefix(ctx, a.dir, a.out); err != nil {
		return stop, err
	}
	root, err := GameRoot(a.cfg.GameDir)
	if err != nil {
		return stop, err
	}
	exe, err := buildMirror(root, filepath.Join(a.dir, "game"), filepath.Join(a.dir, "mod", "wer.dll"), m)
	if err != nil {
		return stop, err
	}
	a.mgr = a.newManager(exe, wineExe(a.dir))
	a.prepared = true
	return stop, nil
}

func (a *agent) newManager(exe, wine string) *server.Manager {
	return server.NewManager(server.ManagerConfig{
		GameBinary: exe, WineExe: wine, PortStart: a.cfg.PortStart, PortEnd: a.cfg.PortEnd,
		MaxInstances: server.AutoMaxInstances, LogDir: filepath.Join(a.dir, "logs"), AllowMock: a.allowMock, LogTo: a.out,
	})
}

// capacity is how many matches this host may run now: what the machine
// carries, capped by the owner's own limit.
func (a *agent) capacity(running int) (limit int, canStart bool) {
	if a.mgr == nil {
		return 0, false
	}
	st := a.mgr.Limit()
	limit = st.Limit
	if limit <= 0 {
		limit = a.mgr.PortCapacity()
	}
	if a.cfg.MaxMatches > 0 && a.cfg.MaxMatches < limit {
		limit = a.cfg.MaxMatches
	}
	return limit, a.prepared && running < limit && !a.mgr.AtCapacity() && a.mgr.PortsInUse() < a.mgr.PortCapacity()
}

func (a *agent) pollRequest() PollRequest {
	a.mu.Lock()
	defer a.mu.Unlock()
	req := PollRequest{Version: Version, Running: []RunningMatch{}}
	for _, m := range a.matches {
		players, _, _ := m.inst.PlayerState()
		req.Running = append(req.Running, RunningMatch{OrderID: m.orderID, Port: m.inst.Port, Ready: m.inst.Ready(), Players: players})
	}
	sort.Slice(req.Running, func(i, j int) bool { return req.Running[i].OrderID < req.Running[j].OrderID })
	req.Limit, req.CanStart = a.capacity(len(req.Running))
	if a.mgr != nil {
		st := a.mgr.Limit()
		req.CPUUsed, req.MemFree = st.CPUUsed, st.MemoryFree>>20
	}
	return req
}

func (a *agent) changed() {
	select {
	case a.kick <- struct{}{}:
	default:
	}
}

// loop polls until ctx ends.
func (a *agent) loop(ctx context.Context) error {
	backoff := time.Second
	state := ""
	for ctx.Err() == nil {
		pctx, cancel := context.WithCancel(ctx)
		done := make(chan struct{})
		go func() { // a change cuts the wait short
			select {
			case <-a.kick:
				cancel()
			case <-done:
			}
		}()
		var reply PollReply
		err := a.client.call(pctx, "poll", a.pollRequest(), &reply)
		close(done)
		cut := pctx.Err() != nil && ctx.Err() == nil
		cancel()
		switch {
		case ctx.Err() != nil:
			return nil
		case cut:
			continue
		case err != nil:
			var refused apiError
			if errors.As(err, &refused) && refused.Status == http.StatusForbidden {
				a.logf("the server does not accept this host (%v); run setup again if the request expired", err)
				backoff = 5 * time.Minute
			} else {
				a.logf("connection: %v; trying again in %s", err, backoff)
			}
			select {
			case <-ctx.Done():
				return nil
			case <-time.After(backoff):
			}
			backoff = min(backoff*2, time.Minute)
			continue
		}
		backoff = time.Second
		if reply.State != state {
			a.logf("this host is %s", reply.State)
			state = reply.State
		}
		for _, o := range reply.Orders {
			a.handle(ctx, o)
		}
		a.mu.Lock()
		stale := reply.ManifestSHA != "" && reply.ManifestSHA != a.manifestSHA && len(a.matches) == 0
		a.mu.Unlock()
		if stale {
			// New game files or mod on the server: prepare again. The old
			// display is kept.
			a.logf("the server's file list changed; restart the agent to use it")
			return errRestart
		}
	}
	return nil
}

// errRestart ends the run so that systemd starts the agent with the new files.
var errRestart = errors.New("the server's files changed: restart")

func (a *agent) handle(ctx context.Context, o Order) {
	switch o.Type {
	case OrderPing:
		go func() {
			if err := a.client.call(ctx, "pong", PongRequest{Nonce: o.ID}, nil); err != nil {
				a.logf("ping: %v", err)
			}
		}()
	case OrderProbe:
		go a.probe(ctx, o)
	case OrderStart:
		err := a.start(o)
		res := OrderResult{OrderID: o.ID, OK: err == nil}
		if err != nil {
			res.Error = clip(err.Error(), 300)
			a.logf("start refused: %v", err)
		}
		if err := a.client.call(ctx, "order", res, nil); err != nil {
			a.logf("report start: %v", err)
		}
		a.changed()
	case OrderStop:
		a.mu.Lock()
		m := a.matches[o.ID]
		a.mu.Unlock()
		if m != nil {
			a.logf("stopping the match on port %d (the server asked)", m.inst.Port)
			go func() { _ = m.inst.Stop(10 * time.Second) }()
		}
	default:
		a.logf("unknown order %q ignored", clip(o.Type, 20))
	}
}

func (a *agent) start(o Order) error {
	gm, err := checkStartOrder(o, a.cfg.PortStart, a.cfg.PortEnd)
	if err != nil {
		return err
	}
	a.mu.Lock()
	_, have := a.matches[o.ID]
	running := len(a.matches)
	a.mu.Unlock()
	if have {
		return nil // delivered twice
	}
	if _, ok := a.capacity(running); !ok {
		return errors.New("no free slot")
	}
	opts, err := api.HostURLOptions(o.FleetTier, o.TeamSize, o.MaxPlayers, o.TeamAI)
	if err != nil {
		return err
	}
	mode, err := gamedata.NormalizeGameMode(o.Mode) // as POST /instances does
	if err != nil {
		return err
	}
	rel, err := startRelay(o.ID, o.MatchID, a.client.forwardBattle, a.logf)
	if err != nil {
		return err
	}
	inst, err := a.mgr.Start(server.StartOptions{
		Map: gm, GameMode: mode, Port: o.Port, MaxPlayers: o.MaxPlayers, URLOptions: opts,
		MatchID: o.MatchID, Env: []string{"DN_MMOG_HTTP=" + rel.addr},
	})
	if err != nil {
		rel.Close()
		return err
	}
	m := &hostedMatch{orderID: o.ID, inst: inst, relay: rel}
	a.mu.Lock()
	a.matches[o.ID] = m
	a.mu.Unlock()
	a.logf("match started: %s on %s, port %d", o.Mode, o.Map, inst.Port)
	go a.watch(m)
	return nil
}

// watch reports when a match becomes ready and when it ends.
func (a *agent) watch(m *hostedMatch) {
	ready := false
	t := time.NewTicker(500 * time.Millisecond)
	defer t.Stop()
	for {
		select {
		case <-m.inst.Done():
			m.relay.Close()
			a.mu.Lock()
			delete(a.matches, m.orderID)
			a.mu.Unlock()
			a.logf("match on port %d ended", m.inst.Port)
			a.changed()
			return
		case <-t.C:
			if !ready && m.inst.Ready() {
				ready = true
				a.changed()
			}
		}
	}
}

// probe answers the server's UDP test: it listens on the named ports and
// sends back packets that start with the nonce, unchanged, so a reply is never
// larger than what came in.
func (a *agent) probe(ctx context.Context, o Order) {
	if len(o.Nonce) < 16 || len(o.Ports) > 8 {
		return
	}
	var conns []*net.UDPConn
	ready := ProbeReady{ProbeID: o.ID, Ports: []int{}}
	for _, p := range o.Ports {
		if p < a.cfg.PortStart || p > a.cfg.PortEnd {
			continue
		}
		c, err := net.ListenUDP("udp4", &net.UDPAddr{Port: p})
		if err != nil {
			continue // a match has the port
		}
		conns = append(conns, c)
		ready.Ports = append(ready.Ports, p)
		go echo(c, o.Nonce, time.Now().Add(8*time.Second))
	}
	if err := a.client.call(ctx, "probe", ready, nil); err != nil {
		a.logf("port test: %v", err)
	}
	for _, c := range conns {
		_ = c.Close()
	}
}

func echo(c *net.UDPConn, nonce string, until time.Time) {
	_ = c.SetReadDeadline(until)
	buf := make([]byte, 128)
	for i := 0; i < 100; i++ {
		n, from, err := c.ReadFromUDP(buf)
		if err != nil {
			return
		}
		if n <= 64 && n >= len(nonce) && string(buf[:len(nonce)]) == nonce {
			_, _ = c.WriteToUDP(buf[:n], from)
		}
	}
}

// runAgent is "agent run".
func runAgent(ctx context.Context, dir, archive string, allowMock bool, out io.Writer) error {
	a, err := newAgent(dir, out)
	if err != nil {
		return err
	}
	a.allowMock, a.archive = allowMock, archive
	var stop func()
	for wait := 5 * time.Second; ; wait = min(wait*2, 5*time.Minute) {
		stop, err = a.prepare(ctx)
		if err == nil {
			break
		}
		a.logf("not ready to host: %v", err)
		_ = a.sendInfo(ctx) // the operator sees what is wrong
		stop()
		select {
		case <-ctx.Done():
			return nil
		case <-time.After(wait):
		}
	}
	defer stop()
	defer a.mgr.Shutdown()
	stopLoad := make(chan struct{})
	defer close(stopLoad)
	go a.mgr.MeasureLoad(stopLoad)
	if err := a.sendInfo(ctx); err != nil {
		a.logf("report: %v", err)
	}
	a.logf("host %s ready, UDP ports %d-%d", ShortCode(a.client.publicKey()), a.cfg.PortStart, a.cfg.PortEnd)
	return a.loop(ctx)
}
