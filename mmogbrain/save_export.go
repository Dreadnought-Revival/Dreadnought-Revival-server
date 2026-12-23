package main

// GET /launcher/save: the player's own save, for offline mode on their PC
// (savefile/). It is one way. Nothing on the server accepts a save: there is no
// route, request or subcommand that reads one back (save_export_test.go).

import (
	"bytes"
	"encoding/json"
	"errors"
	"net/http"
	"strings"
	"sync"
	"time"

	"github.com/sirupsen/logrus"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/savefile"
)

const (
	// The launcher asks after sign-in and after each game: a handful an hour.
	saveExportBurst  = 5
	saveExportRefill = time.Minute
)

// saveExportLimiter is a token bucket per player.
type saveExportLimiter struct {
	mu      sync.Mutex
	buckets map[string]*saveExportBucket
}

type saveExportBucket struct {
	tokens int
	filled time.Time
}

var saveExports = &saveExportLimiter{buckets: map[string]*saveExportBucket{}}

// allow takes one request from pid's bucket.
func (l *saveExportLimiter) allow(pid string, now time.Time) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	b := l.buckets[pid]
	if b == nil {
		b = &saveExportBucket{tokens: saveExportBurst, filled: now}
		l.buckets[pid] = b
	}
	if n := int(now.Sub(b.filled) / saveExportRefill); n > 0 {
		b.tokens, b.filled = min(b.tokens+n, saveExportBurst), b.filled.Add(time.Duration(n)*saveExportRefill)
	}
	if b.tokens <= 0 {
		return false
	}
	b.tokens--
	return true
}

// launcherSaveHandler: GET /launcher/save, through the public gateway like
// /launcher/clock, with the player's token as "Authorization: Bearer". The
// account is the token's and nothing else in the request is read.
func launcherSaveHandler(w http.ResponseWriter, r *http.Request) {
	token := strings.TrimSpace(strings.TrimPrefix(r.Header.Get("Authorization"), "Bearer "))
	pid, err := protocol.ExtractVerifiedPlayerPIDFromJWT(token, mmogJWTSecret(), "launcher", "dreadnought")
	pid = protocol.NormalizePlayerPID(pid)
	if err != nil || pid == "" {
		http.Error(w, `{"error":"sign in first"}`, http.StatusUnauthorized)
		return
	}
	if adminPlayerBanned(pid) {
		http.Error(w, `{"error":"this account is banned"}`, http.StatusForbidden)
		return
	}
	if !saveExports.allow(pid, time.Now()) {
		w.Header().Set("Retry-After", "60")
		http.Error(w, `{"error":"too many requests, try again in a minute"}`, http.StatusTooManyRequests)
		return
	}
	database := currentMmogPlayerStateDB()
	if database == nil {
		http.Error(w, `{"error":"unavailable"}`, http.StatusServiceUnavailable)
		return
	}
	save, err := savefile.Export(r.Context(), database, pid)
	if errors.Is(err, savefile.ErrNoPlayer) {
		http.Error(w, `{"error":"no saved progress yet"}`, http.StatusNotFound)
		return
	}
	if err != nil {
		logrus.WithError(err).Warn("save export failed")
		http.Error(w, `{"error":"could not read the save"}`, http.StatusInternalServerError)
		return
	}
	// Built whole before sending: the database has one connection, and a slow
	// download must not hold it.
	var body bytes.Buffer
	if err := json.NewEncoder(&body).Encode(save); err != nil {
		http.Error(w, `{"error":"could not read the save"}`, http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	_, _ = w.Write(body.Bytes())
}
