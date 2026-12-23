package main

// Logs of offline games, which a player sends by hand ("Send offline logs" in
// the launcher). They come through the same endpoints as the online logs and
// crash reports, marked offline=1, and are kept apart: their own table
// (client_offline_logs) and folder (offline-logs beside the database), so that
// nothing that counts crashes or logins over client_logs, client_crashes or
// their folders sees them, and none of them can take an online log's place.
//
// The limits are the online ones, counted separately (an offline upload never
// uses up what the next online log needs); the disk they may take is what the
// online files of that kind leave free.
//
// The launcher does not commit an upload unless the answer to its first part
// carries "offline": a server without this file would file it with the online
// logs.

import (
	"compress/gzip"
	"database/sql"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"github.com/gorilla/mux"
	"github.com/sirupsen/logrus"
)

const (
	offlineKindLog   = "log"
	offlineKindCrash = "crash"
)

// clientOfflineDir is where the files go; configureClientLogs sets it beside
// the database.
var clientOfflineDir = "offline-logs"

// clientOfflineStored is the row of an upload this player already sent: a log
// by its game's start, a crash report by its folder name.
func clientOfflineStored(database *sql.DB, pid, kind, name string, modified int64) (int64, bool) {
	var id int64
	var err error
	switch {
	case kind == offlineKindCrash:
		err = database.QueryRow(`SELECT id FROM client_offline_logs WHERE user_id=? AND kind=? AND name=?`, pid, kind, name).Scan(&id)
	case modified > 0:
		err = database.QueryRow(`SELECT id FROM client_offline_logs WHERE user_id=? AND kind=? AND log_modified=?`, pid, kind, modified).Scan(&id)
	default:
		return 0, false
	}
	return id, err == nil
}

// clientOfflineAllowUpload is the day limit, and for logs the gap, of offline
// uploads; it answers 429 itself.
func clientOfflineAllowUpload(w http.ResponseWriter, database *sql.DB, pid, kind string, gap bool) bool {
	limit := clientLogPerDay
	if kind == offlineKindCrash {
		limit = clientCrashPerDay
	}
	var today int
	_ = database.QueryRow(`SELECT COUNT(*) FROM client_offline_logs WHERE user_id=? AND kind=? AND uploaded_at > datetime('now','-1 day')`, pid, kind).Scan(&today)
	if today >= limit {
		http.Error(w, `{"error":"too many uploads today"}`, http.StatusTooManyRequests)
		return false
	}
	if !gap {
		return true
	}
	return clientLogGap(w, pid+" offline")
}

func insertClientOffline(database *sql.DB, pid, kind, name string, meta clientLogMeta, files, bytes int64, rel string) (int64, error) {
	res, err := database.Exec(`INSERT INTO client_offline_logs(user_id, kind, name, log_modified, seconds, launcher_version, files, bytes, path)
		VALUES(?,?,?,?,?,?,?,?,?)`, pid, kind, name, meta.modified, meta.seconds, meta.version, files, bytes, filepath.ToSlash(rel))
	if err != nil {
		logrus.WithError(err).Warn("launcher offline log: could not save the row")
		return 0, err
	}
	id, _ := res.LastInsertId()
	logrus.WithFields(logrus.Fields{"id": id, "kind": kind, "bytes": bytes, "launcher": meta.version}).Info("launcher offline log: saved")
	return id, nil
}

type clientOfflineRow struct {
	ID      int64  `json:"id"`
	At      string `json:"uploaded_at"`
	Kind    string `json:"kind"`
	Name    string `json:"name"`
	Seconds int64  `json:"seconds"`
	Version string `json:"launcher_version"`
	Files   int64  `json:"files"`
	Bytes   int64  `json:"bytes"`
	Stored  int64  `json:"stored_bytes"`
	path    string
	user    string
}

// clientOfflineRows closes its result set before it returns (single DB
// connection).
func clientOfflineRows(database *sql.DB, where string, args ...any) []clientOfflineRow {
	out := []clientOfflineRow{}
	rows, err := database.Query(`SELECT id, uploaded_at, kind, name, seconds, launcher_version, files, bytes, path, user_id
		FROM client_offline_logs `+where, args...)
	if err != nil {
		return out
	}
	defer rows.Close()
	for rows.Next() {
		var c clientOfflineRow
		if rows.Scan(&c.ID, &c.At, &c.Kind, &c.Name, &c.Seconds, &c.Version, &c.Files, &c.Bytes, &c.path, &c.user) == nil {
			if p, ok := clientOfflinePath(c.path); ok {
				if st, err := os.Stat(p); err == nil {
					c.Stored = st.Size()
				}
			}
			out = append(out, c)
		}
	}
	return out
}

func playerClientOfflineLogs(database *sql.DB, pid string, limit int) []clientOfflineRow {
	return clientOfflineRows(database, `WHERE user_id=? ORDER BY id DESC LIMIT ?`, pid, limit)
}

// clientOfflinePath is the file of a row's path, refusing anything that would
// leave the offline-logs folder.
func clientOfflinePath(rel string) (string, bool) {
	p := filepath.Join(clientOfflineDir, filepath.FromSlash(rel))
	r, err := filepath.Rel(clientOfflineDir, p)
	if err != nil || r == ".." || strings.HasPrefix(r, ".."+string(filepath.Separator)) {
		return "", false
	}
	return p, true
}

// pruneClientOffline deletes offline files older than clientLogKeepDays, then
// the oldest past what the online files of their kind leave of the player's and
// the total limit. It never touches an online file. The caller holds
// clientLogPruneMu.
func pruneClientOffline(database *sql.DB) {
	type use struct {
		total  int64
		player map[string]int64
	}
	used := map[string]*use{offlineKindLog: {player: map[string]int64{}}, offlineKindCrash: {player: map[string]int64{}}}
	for _, c := range clientLogRows(database, ``) {
		used[offlineKindLog].total += c.Stored
		used[offlineKindLog].player[c.user] += c.Stored
	}
	for _, c := range clientCrashRows(database, ``) {
		used[offlineKindCrash].total += c.Stored
		used[offlineKindCrash].player[c.user] += c.Stored
	}
	cutoff := time.Now().UTC().AddDate(0, 0, -clientLogKeepDays).Format("2006-01-02 15:04:05")
	for _, c := range clientOfflineRows(database, `ORDER BY id DESC`) {
		u, total, player := used[offlineKindLog], clientLogMaxBytes, clientLogPlayerMaxBytes
		if c.Kind == offlineKindCrash {
			u, total, player = used[offlineKindCrash], clientCrashMaxBytes, clientCrashPlayerMaxBytes
		}
		if c.At >= cutoff && u.total+c.Stored <= total && u.player[c.user]+c.Stored <= player {
			u.total += c.Stored
			u.player[c.user] += c.Stored
			continue
		}
		if p, ok := clientOfflinePath(c.path); ok {
			_ = os.Remove(p)
		}
		_, _ = database.Exec(`DELETE FROM client_offline_logs WHERE id=?`, c.ID)
	}
}

func init() { adminRegisterAPI(registerAdminClientOffline) }

func registerAdminClientOffline(api *mux.Router) {
	api.HandleFunc("/client-offline-logs/{id}", adminAPIClientOfflineDownload).Methods(http.MethodGet)
}

// adminAPIClientOfflineDownload sends one offline log (text) or crash report
// (zip).
func adminAPIClientOfflineDownload(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil {
		http.Error(w, `{"error":"not ready"}`, http.StatusServiceUnavailable)
		return
	}
	id, err := strconv.ParseInt(mux.Vars(r)["id"], 10, 64)
	if err != nil || id <= 0 {
		http.Error(w, `{"error":"log id must be a number"}`, http.StatusBadRequest)
		return
	}
	var pid, kind, rel, at string
	if err := database.QueryRow(`SELECT user_id, kind, path, uploaded_at FROM client_offline_logs WHERE id=?`, id).Scan(&pid, &kind, &rel, &at); err != nil {
		http.Error(w, `{"error":"no such log"}`, http.StatusNotFound)
		return
	}
	p, ok := clientOfflinePath(rel)
	if !ok {
		http.Error(w, `{"error":"no such log"}`, http.StatusNotFound)
		return
	}
	//nolint:gosec // p is checked to stay inside clientOfflineDir.
	f, err := os.Open(p)
	if err != nil {
		http.Error(w, `{"error":"the file is gone"}`, http.StatusNotFound)
		return
	}
	defer f.Close()
	_ = http.NewResponseController(w).SetWriteDeadline(time.Now().Add(10 * time.Minute))
	stamp := strings.NewReplacer(" ", "_", ":", "-").Replace(at)
	w.Header().Set("Cache-Control", "no-store")
	send := func(contentType, name string, body io.Reader) {
		w.Header().Set("Content-Type", contentType)
		w.Header().Set("Content-Disposition", `attachment; filename="`+name+`"`)
		_, _ = io.Copy(w, body)
	}
	short := pid[:min(8, len(pid))]
	switch {
	case kind == offlineKindCrash:
		send("application/zip", fmt.Sprintf("offline-crash-%s-%s.zip", short, stamp), f)
	case r.URL.Query().Get("gzip") == "1":
		send("application/gzip", fmt.Sprintf("offline-%s-%s.log.gz", short, stamp), f)
	default:
		zr, err := gzip.NewReader(f)
		if err != nil {
			http.Error(w, `{"error":"the file is damaged"}`, http.StatusInternalServerError)
			return
		}
		send("text/plain; charset=utf-8", fmt.Sprintf("offline-%s-%s.log", short, stamp), zr)
	}
}
