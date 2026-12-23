package main

// Starting and stopping the services offline play needs: mmogbrain (sign-in,
// hangar, matchmaking, results; its own gateway and Firmament listeners) and
// dn-dedicated (the battle server). The game resolves no other backend, so
// gateway, auth-server, legacy-api and master-server are not started.

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

type stack struct {
	procs  []*child
	exited chan string // the name of a service that ended by itself
	once   sync.Once
	unlock func()

	controlURL, key string
}

type child struct {
	name string
	cmd  *exec.Cmd
	log  *os.File
	done chan struct{}
}

// ports are the loopback ports of this run.
type ports struct {
	http, gateway, firmament, control, battle int
}

const battlePorts = 4

func startOffline(ctx context.Context, o options) (_ *stack, ready event, err error) {
	s := &stack{exited: make(chan string, 2)}
	defer func() {
		if err != nil {
			s.stop(5 * time.Second)
		}
	}()
	logs := filepath.Join(o.data, "logs")
	if err := os.MkdirAll(logs, 0o700); err != nil {
		return s, ready, err
	}
	if s.unlock, err = lockData(filepath.Join(o.data, "lock")); err != nil {
		return s, ready, errors.New("offline mode is already running on this PC")
	}
	// Everything started from here on ends with this process.
	if err := guardChildren(); err != nil {
		return s, ready, fmt.Errorf("process guard: %w", err)
	}

	mmogbrain := filepath.Join(o.pkg, "mmogbrain"+exeSuffix)
	dedicated := filepath.Join(o.pkg, "dn-dedicated"+exeSuffix)
	mod := filepath.Join(o.pkg, "dn_host_loadout.dll")
	gameData := filepath.Join(o.pkg, "data")
	for _, f := range []string{mmogbrain, dedicated, mod, gameData} {
		if _, err := os.Stat(f); err != nil {
			return s, ready, fmt.Errorf("the offline package is incomplete: %s is missing", f)
		}
	}

	certs, err := ensureCerts(filepath.Join(o.data, "certs"), time.Now())
	if err != nil {
		return s, ready, err
	}
	prof, err := openProfile(o.data, o.save, o.name)
	if err != nil {
		return s, ready, err
	}
	if err := endOldMatches(prof.DB); err != nil {
		return s, ready, fmt.Errorf("open the profile: %w", err)
	}
	hostExe, err := prepareHost(o.game, filepath.Join(o.data, "host"), mod)
	if err != nil {
		return s, ready, fmt.Errorf("prepare the battle server folder: %w", err)
	}
	p, err := pickPorts()
	if err != nil {
		return s, ready, err
	}

	// New secrets every run; they are never written down.
	secrets := make([]string, 3)
	for i := range secrets {
		if secrets[i], err = randomHex(32); err != nil {
			return s, ready, err
		}
	}
	jwtSecret, adminKey, internalKey := secrets[0], secrets[1], secrets[2]
	s.key = internalKey
	s.controlURL = "http://" + loopbackAddr(p.control)
	httpURL := "http://" + loopbackAddr(p.http)

	brain := exec.Command(mmogbrain)
	brain.Dir = logs // mmogbrain.log is written to the working directory
	brain.Env = append(cleanEnv(os.Environ()), mmogbrainEnv(p, certs, prof.DB, gameData, jwtSecret, adminKey, internalKey)...)
	if err := s.start("mmogbrain", brain, logs, false); err != nil {
		return s, ready, err
	}
	if err := s.waitHealthy(ctx, "mmogbrain", httpURL+"/health", loopbackAddr(p.gateway), loopbackAddr(p.firmament)); err != nil {
		return s, ready, err
	}

	host := exec.Command(dedicated, dedicatedArgs(p, hostExe, filepath.Join(logs, "battle"))...)
	host.Dir = logs
	host.Env = append(cleanEnv(os.Environ()), dedicatedEnv(p, internalKey)...)
	// Low priority: the battle server inherits it, so the player's own game
	// gets the processor first.
	if err := s.start("dn-dedicated", host, logs, true); err != nil {
		return s, ready, err
	}
	if err := s.waitHealthy(ctx, "dn-dedicated", s.controlURL+"/health"); err != nil {
		return s, ready, err
	}

	token, err := signToken([]byte(jwtSecret), prof, time.Now())
	if err != nil {
		return s, ready, err
	}
	ready = event{
		Event:       "ready",
		GatewayHost: "127.0.0.1", GatewayPort: strconv.Itoa(p.gateway),
		FirmamentHost: "127.0.0.1", FirmamentPort: strconv.Itoa(p.firmament),
		HTTP: httpURL, Token: token, Username: prof.Username,
		CACert: certs.CACert, Profile: prof.Name, SaveDate: prof.SaveDate,
	}
	return s, ready, nil
}

func mmogbrainEnv(p ports, c certFiles, db, gameData, jwtSecret, adminKey, internalKey string) []string {
	return []string{
		"ADDR=" + loopbackAddr(p.http),
		"GATEWAY_ADDR=" + loopbackAddr(p.gateway), "GATEWAY_CERT=" + c.ServerCert, "GATEWAY_KEY=" + c.ServerKey,
		"FIRMAMENT_ADDR=" + loopbackAddr(p.firmament), "FIRMAMENT_CERT=" + c.FirmamentCert, "FIRMAMENT_KEY=" + c.FirmamentKey,
		"GAME_MGR_URL=http://" + loopbackAddr(p.control),
		// Nothing but the dashboard uses the account service; there is none.
		"AUTH_URL=http://127.0.0.1:1",
		"DB_PATH=" + db, "DATA_DIR=" + gameData,
		"SERVER_IP=127.0.0.1",
		"JWT_SECRET=" + jwtSecret, "ADMIN_KEY=" + adminKey, "INTERNAL_API_KEY=" + internalKey,
		// One player: a match forms at once, is never joined late, and the
		// bots fill both teams as they do online.
		"DN_MATCH_AUTOSCALE=0", "PLAYERS_PER_MATCH=1", "DN_MATCH_BACKFILL_WINDOW=0",
		// The fallback for a battle server that never reports ready. A first
		// load on a slow disk takes longer than the server's 45 s.
		"DN_CONNECT_PUSH_DELAY=180s",
	}
}

func dedicatedArgs(p ports, hostExe, logs string) []string {
	return []string{
		"serve",
		"--addr", loopbackAddr(p.control),
		"--game-binary", hostExe,
		"--wine", "none", // this is a Windows program; under Wine it is already there
		"--server-ip", "127.0.0.1",
		"--port-start", strconv.Itoa(p.battle),
		"--port-end", strconv.Itoa(p.battle + battlePorts - 1),
		"--max-instances", "1",
		"--log-dir", logs,
	}
}

func dedicatedEnv(p ports, internalKey string) []string {
	return []string{
		"INTERNAL_API_KEY=" + internalKey,
		"DN_BIND_IP=127.0.0.1",
		// One battle server at a time: an empty one must go before the next.
		"DN_IDLE_STOP=15s",
		// Where the battle-server mod reports and asks (its own default is
		// port 8083).
		"DN_MMOG_HTTP=" + loopbackAddr(p.http),
		// The host's Saved folder, apart from the player's own game.
		"DN_SAVED_DIR_SUFFIX=OfflineHost",
	}
}

// serverSettings are the variables the services read. What the player's
// environment happens to hold must not change them.
var serverSettings = []string{
	"ADDR", "ADMIN_KEY", "ADMIN_UI_", "AUTH_URL", "BACKUP_DIR", "CLIENT_", "DATA_DIR", "DB_PATH", "DN_",
	"FIRMAMENT_", "GAME_", "GATEWAY_", "INTERNAL_API_KEY", "JWT_SECRET", "MASTER_URL", "MMOG_HOST",
	"PLAYERS_PER_MATCH", "PORT_RANGE_", "PUBLIC_HOST", "SERVER_",
}

func cleanEnv(env []string) []string {
	var out []string
next:
	for _, kv := range env {
		name, _, _ := strings.Cut(kv, "=")
		name = strings.ToUpper(name)
		for _, s := range serverSettings {
			if name == s || (strings.HasSuffix(s, "_") && strings.HasPrefix(name, s)) {
				continue next
			}
		}
		out = append(out, kv)
	}
	return out
}

func loopbackAddr(port int) string { return net.JoinHostPort("127.0.0.1", strconv.Itoa(port)) }

func randomHex(n int) (string, error) {
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		return "", err
	}
	return hex.EncodeToString(b), nil
}

// pickPorts takes the usual ports where they are free, else any free ones.
func pickPorts() (ports, error) {
	var p ports
	var held []io.Closer // until all are chosen, so no two are the same
	defer func() {
		for _, c := range held {
			_ = c.Close()
		}
	}()
	for _, want := range []struct {
		port   *int
		prefer int
	}{{&p.http, 8083}, {&p.gateway, 65443}, {&p.firmament, 48843}, {&p.control, 8085}} {
		l, err := net.Listen("tcp", loopbackAddr(want.prefer))
		if err != nil {
			if l, err = net.Listen("tcp", loopbackAddr(0)); err != nil {
				return p, fmt.Errorf("no free port on this PC: %w", err)
			}
		}
		held = append(held, l)
		*want.port = l.Addr().(*net.TCPAddr).Port
	}
	for base := 7777; base < 8777; base += battlePorts {
		var udp []io.Closer
		for i := 0; i < battlePorts; i++ {
			c, err := net.ListenPacket("udp", loopbackAddr(base+i))
			if err != nil {
				break
			}
			udp = append(udp, c)
		}
		held = append(held, udp...)
		if len(udp) == battlePorts {
			p.battle = base
			return p, nil
		}
	}
	return p, errors.New("no free UDP ports on this PC")
}

func (s *stack) start(name string, cmd *exec.Cmd, logs string, lowPriority bool) error {
	log, err := os.Create(filepath.Join(logs, name+".out.log"))
	if err != nil {
		return err
	}
	cmd.Stdout, cmd.Stderr = log, log
	configureChild(cmd, lowPriority)
	if err := cmd.Start(); err != nil {
		_ = log.Close()
		return fmt.Errorf("start %s: %w", name, err)
	}
	c := &child{name: name, cmd: cmd, log: log, done: make(chan struct{})}
	s.procs = append(s.procs, c)
	go func() {
		_ = cmd.Wait()
		close(c.done)
		s.exited <- name
	}()
	return nil
}

// waitHealthy waits for a service's health page and listeners.
func (s *stack) waitHealthy(ctx context.Context, name, health string, listeners ...string) error {
	client := &http.Client{Timeout: 2 * time.Second, Transport: &http.Transport{Proxy: nil}}
	deadline := time.Now().Add(120 * time.Second)
	for {
		ok := false
		if resp, err := client.Get(health); err == nil {
			_ = resp.Body.Close()
			ok = resp.StatusCode == http.StatusOK
		}
		for _, addr := range listeners {
			c, err := net.DialTimeout("tcp", addr, time.Second)
			if err != nil {
				ok = false
				break
			}
			_ = c.Close()
		}
		if ok {
			return nil
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case n := <-s.exited:
			return fmt.Errorf("%s stopped while starting, see %s.out.log in the logs folder", n, n)
		case <-time.After(200 * time.Millisecond):
		}
		if time.Now().After(deadline) {
			return fmt.Errorf("%s did not start in time, see %s.out.log in the logs folder", name, name)
		}
	}
}

// stop ends the battle servers and then the services.
func (s *stack) stop(timeout time.Duration) {
	s.once.Do(func() {
		s.stopBattleServers()
		for i := len(s.procs) - 1; i >= 0; i-- {
			killChild(s.procs[i].cmd)
		}
		deadline := time.After(timeout)
		for _, c := range s.procs {
			select {
			case <-c.done:
			case <-deadline:
			}
			_ = c.log.Close()
		}
		if s.unlock != nil {
			s.unlock()
		}
	})
}

func (s *stack) stopBattleServers() {
	if s.controlURL == "" {
		return
	}
	client := &http.Client{Timeout: 5 * time.Second, Transport: &http.Transport{Proxy: nil}}
	resp, err := client.Get(s.controlURL + "/instances")
	if err != nil {
		return
	}
	var list struct {
		Instances []struct {
			ID string `json:"id"`
		} `json:"instances"`
	}
	err = json.NewDecoder(io.LimitReader(resp.Body, 1<<20)).Decode(&list)
	_ = resp.Body.Close()
	if err != nil {
		return
	}
	for _, inst := range list.Instances {
		req, err := http.NewRequest(http.MethodDelete, s.controlURL+"/instances/"+inst.ID, nil)
		if err != nil {
			continue
		}
		req.Header.Set("X-Internal-Key", s.key)
		if resp, err := client.Do(req); err == nil {
			_ = resp.Body.Close()
		}
	}
}
