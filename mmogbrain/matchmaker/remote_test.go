package matchmaker

import (
	"database/sql"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/remotehost"
	"github.com/sirupsen/logrus"
)

type fakeHosts struct {
	prefer, place bool
	placed        []remotehost.MatchSpec
	stopped       []string
}

func (f *fakeHosts) Prefer() bool { return f.prefer }
func (f *fakeHosts) Place(spec remotehost.MatchSpec) (remotehost.Placement, bool) {
	f.placed = append(f.placed, spec)
	if !f.place {
		return remotehost.Placement{}, false
	}
	return remotehost.Placement{HostID: "h1", Trial: true, IP: "192.0.2.9", Port: 7801, InstanceID: remotehost.InstancePrefix + "o1", MatchID: "bm-remote"}, true
}
func (f *fakeHosts) State(string) (bool, bool, bool)   { return true, true, true }
func (f *fakeHosts) Stop(id string)                    { f.stopped = append(f.stopped, id) }
func (f *fakeHosts) AddPlayers(string, []string)       {}
func (f *fakeHosts) JoinAllowed(string, []string) bool { return true }

func remoteTestRun(t *testing.T, hosts *fakeHosts, localUp bool) (ip, instance, hostID string, trial bool, localCalls int) {
	t.Helper()
	database := pvpTestDB(t)
	for _, ddl := range []string{
		`ALTER TABLE matches ADD COLUMN host_id TEXT NOT NULL DEFAULT ''`,
		`ALTER TABLE matches ADD COLUMN host_trial INTEGER NOT NULL DEFAULT 0`,
	} {
		if _, err := database.Exec(ddl); err != nil {
			t.Fatal(err)
		}
	}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method == http.MethodPost {
			localCalls++
		}
		if !localUp {
			w.WriteHeader(http.StatusServiceUnavailable)
			return
		}
		w.WriteHeader(http.StatusCreated)
		_, _ = w.Write([]byte(`{"ip":"192.0.2.5","port":7777,"instance_id":"inst-1","match_id":"bm-local"}`))
	}))
	defer srv.Close()
	log := logrus.New()
	log.SetLevel(logrus.PanicLevel)
	m := &Matchmaker{DB: database, Log: log, GameMgrURL: srv.URL, InternalKey: "k", PlayersPerMatch: 2}
	if hosts != nil {
		m.Remote = hosts
	}
	queuePlayer(t, database, "q1", "alice", "TDM", "2026-08-04T10:00:00Z")
	queuePlayer(t, database, "q2", "bob", "TDM", "2026-08-04T10:00:05Z")
	err := m.formMatch("TDM", 1, 1)
	scan := database.QueryRow(`SELECT server_ip, instance_id, host_id, host_trial FROM matches`).Scan(&ip, &instance, &hostID, &trial)
	switch {
	case scan == sql.ErrNoRows:
		if err == nil {
			t.Fatal("no match and no error")
		}
		var waiting int
		_ = database.QueryRow(`SELECT COUNT(*) FROM queue_entries WHERE status='waiting'`).Scan(&waiting)
		if waiting != 2 {
			t.Fatalf("%d players back in the queue", waiting)
		}
	case scan != nil:
		t.Fatal(scan)
	case err != nil:
		t.Fatal(err)
	}
	return
}

func TestRemoteHostChoiceAndFallback(t *testing.T) {
	// No hosts wired, or none that takes it: exactly the local host.
	for _, hosts := range []*fakeHosts{nil, {}, {prefer: true}} {
		ip, instance, hostID, _, calls := remoteTestRun(t, hosts, true)
		if ip != "192.0.2.5" || instance != "inst-1" || hostID != "" || calls != 1 {
			t.Errorf("%+v: %s %s %q, %d local calls", hosts, ip, instance, hostID, calls)
		}
	}
	// Default policy: a host is not asked while the local one takes matches.
	spare := &fakeHosts{place: true}
	if _, _, hostID, _, _ := remoteTestRun(t, spare, true); hostID != "" || len(spare.placed) != 0 {
		t.Errorf("overflow: %q, %d asked", hostID, len(spare.placed))
	}
	// The local host refuses: the match goes to the remote one.
	ip, instance, hostID, trial, _ := remoteTestRun(t, &fakeHosts{place: true}, false)
	if ip != "192.0.2.9" || !strings.HasPrefix(instance, remotehost.InstancePrefix) || hostID != "h1" || !trial {
		t.Errorf("overflow when full: %s %s %q %v", ip, instance, hostID, trial)
	}
	// Preferred: the local host is not asked at all.
	first := &fakeHosts{place: true, prefer: true}
	if _, _, hostID, _, calls := remoteTestRun(t, first, true); hostID != "h1" || calls != 0 {
		t.Errorf("prefer: %q, %d local calls", hostID, calls)
	}
	if got := first.placed[0]; got.Mode != "TDM" || len(got.Players) != 2 {
		t.Errorf("spec %+v", got)
	}
	// Neither: the players go back into the queue.
	remoteTestRun(t, &fakeHosts{}, false)
}
