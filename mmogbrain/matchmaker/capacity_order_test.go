package matchmaker

import (
	"net/http"
	"net/http/httptest"
	"sync/atomic"
	"testing"
	"time"

	"github.com/sirupsen/logrus"
)

// With one free battle server left, the group that has waited longest gets
// it, whatever its mode is called. 2026-11-29: at 8/8 servers a Team
// Elimination player (queued first) lost every freed server to Onslaught and
// TDM queues that sort before "TE".
func TestFreedBattleServerGoesToTheLongestWait(t *testing.T) {
	database := pvpTestDB(t)
	var spawns int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			w.WriteHeader(http.StatusOK)
			_, _ = w.Write([]byte(`{"ready":true,"running":true}`))
			return
		}
		if atomic.AddInt32(&spawns, 1) > 1 {
			// dn-dedicated at its cap
			w.WriteHeader(http.StatusServiceUnavailable)
			_, _ = w.Write([]byte(`{"error":"battle server capacity reached"}`))
			return
		}
		w.WriteHeader(http.StatusCreated)
		_, _ = w.Write([]byte(`{"ip":"10.0.0.73","port":7777,"instance_id":"inst-1"}`))
	}))
	t.Cleanup(srv.Close)
	log := logrus.New()
	log.SetLevel(logrus.PanicLevel)
	m := &Matchmaker{DB: database, Log: log, GameMgrURL: srv.URL, InternalKey: "k", PlayersPerMatch: 1}

	now := time.Now().UTC()
	// The stored formats differ (datetime('now') vs RFC 3339): order by time,
	// not by text.
	queuePlayer(t, database, "q-te", "ann", "TE", now.Add(-5*time.Minute).Format("2006-01-02 15:04:05"))
	queuePlayer(t, database, "q-ons", "olly", "Onslaught", now.Add(-2*time.Minute).Format(time.RFC3339))
	queuePlayer(t, database, "q-tdm", "tess", "TDM", now.Add(-1*time.Minute).Format(time.RFC3339))

	if err := m.tick(); err != nil {
		t.Fatal(err)
	}
	// A matched entry leaves queue_entries; a refused one is put back to waiting.
	waiting := func(id string) bool {
		var n int
		if err := database.QueryRow(`SELECT count(*) FROM queue_entries WHERE id=? AND status='waiting'`, id).Scan(&n); err != nil {
			t.Fatal(err)
		}
		return n == 1
	}
	if waiting("q-te") {
		t.Fatalf("the longest-waiting player (TE, 5 min) is still waiting; the free server went to a later queue")
	}
	for _, id := range []string{"q-ons", "q-tdm"} {
		if !waiting(id) {
			t.Errorf("%s left the queue with no battle server free", id)
		}
	}
	if got := atomic.LoadInt32(&spawns); got != 3 {
		t.Errorf("%d spawn requests, want 3 (one granted, two refused at the cap)", got)
	}
}
