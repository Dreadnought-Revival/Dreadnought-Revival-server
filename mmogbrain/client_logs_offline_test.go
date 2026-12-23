package main

import (
	"fmt"
	"io/fs"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/mux"
)

// offlineEnv is chunkedLogEnv with its own offline and crash folders.
func offlineEnv(t *testing.T) *chunkedLogEnv {
	t.Helper()
	e := newChunkedLogEnv(t)
	oldOffline, oldCrash := clientOfflineDir, clientCrashDir
	clientOfflineDir, clientCrashDir = t.TempDir(), t.TempDir()
	t.Cleanup(func() { clientOfflineDir, clientCrashDir = oldOffline, oldCrash })
	return e
}

// send uploads a log in one part; extra is appended to both requests.
func (e *chunkedLogEnv) send(id string, modified int, text, extra string) (part, commit *httptest.ResponseRecorder) {
	part = e.do(launcherLogPartHandler, "/launcher/log/part", fmt.Sprintf("id=%s&n=0&modified=%d%s", id, modified, extra), e.token, gzipped(e.t, text))
	if part.Code != http.StatusOK || strings.Contains(part.Body.String(), `"duplicate":true`) {
		return part, part
	}
	commit = e.do(launcherLogCommitHandler, "/launcher/log/commit", fmt.Sprintf("id=%s&parts=1&modified=%d&seconds=60&version=1.0.99%s", id, modified, extra), e.token, nil)
	return part, commit
}

func storedFiles(t *testing.T, dir string) []string {
	t.Helper()
	var out []string
	_ = filepath.WalkDir(dir, func(p string, d fs.DirEntry, err error) error {
		if err == nil && !d.IsDir() {
			out = append(out, p)
		}
		return nil
	})
	return out
}

func TestOfflineLogsAreKeptApart(t *testing.T) {
	e := offlineEnv(t)
	database := currentMmogPlayerStateDB()
	id := func(n int) string { return fmt.Sprintf("%032x", n) }

	_, rec := e.send(id(1), 1000, "online line\n", "")
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), `"offline":false`) {
		t.Fatalf("online: %d %s", rec.Code, rec.Body.String())
	}
	online := playerClientLogs(database, e.pid, 10)
	// The same time stamp as the online log, straight after it: neither a
	// duplicate of it nor held back by its gap.
	part, rec := e.send(id(2), 1000, "offline line, LogInit: User: testwinuser\n", "&offline=1")
	if !strings.Contains(part.Body.String(), `"offline":true`) {
		t.Fatalf("the part does not echo the mark: %s", part.Body.String())
	}
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), `"duplicate":false`) || !strings.Contains(rec.Body.String(), `"offline":true`) {
		t.Fatalf("offline: %d %s", rec.Code, rec.Body.String())
	}
	if part, _ := e.send(id(3), 1000, "again\n", "&offline=1"); !strings.Contains(part.Body.String(), `"duplicate":true`) || !strings.Contains(part.Body.String(), `"offline":true`) {
		t.Fatalf("the same game again: %s", part.Body.String())
	}
	if after := playerClientLogs(database, e.pid, 10); len(after) != 1 || after[0] != online[0] {
		t.Fatalf("online rows changed: %+v", after)
	}
	rows := playerClientOfflineLogs(database, e.pid, 10)
	if len(rows) != 1 || rows[0].Kind != offlineKindLog || rows[0].Seconds != 60 || rows[0].Version != "1.0.99" || rows[0].Stored == 0 {
		t.Fatalf("offline rows: %+v", rows)
	}
	if on, off := storedFiles(t, clientLogDir), storedFiles(t, clientOfflineDir); len(on) != 1 || len(off) != 1 {
		t.Fatalf("files: online %v, offline %v", on, off)
	}

	// The download, redacted by the server as well.
	req := mux.SetURLVars(httptest.NewRequest(http.MethodGet, "/x", nil), map[string]string{"id": strconv.FormatInt(rows[0].ID, 10)})
	dl := httptest.NewRecorder()
	adminAPIClientOfflineDownload(dl, req)
	if dl.Code != http.StatusOK || !strings.Contains(dl.Body.String(), "offline line") || strings.Contains(dl.Body.String(), "testwinuser") {
		t.Fatalf("download: %d %q", dl.Code, dl.Body.String())
	}
	if staffMayCall(staffRoleModerator, "GET", "/client-offline-logs/{id}") {
		t.Fatal("a moderator may download logs")
	}

	// Another offline game right after the first: the gap holds.
	if _, rec := e.send(id(4), 2000, "x\n", "&offline=1"); rec.Code != http.StatusTooManyRequests {
		t.Fatalf("second offline log at once: %d", rec.Code)
	}
}

// Offline uploads have their own day limit: they never use up the online one.
func TestOfflineLogsDoNotUseTheOnlineLimit(t *testing.T) {
	e := offlineEnv(t)
	database := currentMmogPlayerStateDB()
	for i := 0; i < clientLogPerDay; i++ {
		if _, err := insertClientOffline(database, e.pid, offlineKindLog, "", clientLogMeta{modified: int64(i + 1)}, 1, 1, "x"); err != nil {
			t.Fatal(err)
		}
	}
	if part, _ := e.send(chunkedTestID, 5000, "x\n", "&offline=1"); part.Code != http.StatusTooManyRequests {
		t.Fatalf("offline past the day limit: %d", part.Code)
	}
	if _, rec := e.send("ffffffffffffffffffffffffffffffff", 5000, "x\n", ""); rec.Code != http.StatusOK {
		t.Fatalf("online after it: %d %s", rec.Code, rec.Body.String())
	}
}

func TestOfflineCrashReportsAreKeptApart(t *testing.T) {
	e := offlineEnv(t)
	database := currentMmogPlayerStateDB()
	zipped := crashZip(t, map[string][]byte{"Report.wer": []byte("Version=1")})
	const report = "AppCrash_DreadGame-Win64_1"
	part := e.do(launcherCrashPartHandler, "/launcher/crash/part", "id="+chunkedTestID+"&n=0&offline=1&report="+report, e.token, gzipped(t, string(zipped)))
	if part.Code != http.StatusOK || !strings.Contains(part.Body.String(), `"offline":true`) {
		t.Fatalf("part: %d %s", part.Code, part.Body.String())
	}
	commit := func() *httptest.ResponseRecorder {
		return e.do(launcherCrashCommitHandler, "/launcher/crash/commit", "id="+chunkedTestID+"&parts=1&offline=1&modified=1000&report="+report, e.token, nil)
	}
	if rec := commit(); rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), `"offline":true`) {
		t.Fatalf("commit: %d %s", rec.Code, rec.Body.String())
	}
	if rec := commit(); !strings.Contains(rec.Body.String(), `"duplicate":true`) {
		t.Fatalf("repeat: %s", rec.Body.String())
	}
	if n := len(playerClientCrashes(database, e.pid, 10)); n != 0 {
		t.Fatalf("%d online crash reports", n)
	}
	rows := playerClientOfflineLogs(database, e.pid, 10)
	if len(rows) != 1 || rows[0].Kind != offlineKindCrash || rows[0].Name != report || rows[0].Files != 1 {
		t.Fatalf("rows: %+v", rows)
	}
	if on, off := storedFiles(t, clientCrashDir), storedFiles(t, clientOfflineDir); len(on) != 0 || len(off) != 1 {
		t.Fatalf("files: online %v, offline %v", on, off)
	}
}

// Past the size limit the offline files go, never an online one.
func TestOfflinePruneKeepsOnlineLogs(t *testing.T) {
	e := offlineEnv(t)
	database := currentMmogPlayerStateDB()
	id := func(n int) string { return fmt.Sprintf("%032x", n) }
	if _, rec := e.send(id(1), 1000, strings.Repeat("online\n", 100), ""); rec.Code != http.StatusOK {
		t.Fatalf("online: %d", rec.Code)
	}
	online := playerClientLogs(database, e.pid, 10)[0]
	old := clientLogPlayerMaxBytes
	clientLogPlayerMaxBytes = online.Stored + 10 // no room for an offline one
	defer func() { clientLogPlayerMaxBytes = old }()
	if _, rec := e.send(id(2), 2000, strings.Repeat("offline\n", 100), "&offline=1"); rec.Code != http.StatusOK {
		t.Fatalf("offline: %d", rec.Code)
	}
	if n := len(playerClientLogs(database, e.pid, 10)); n != 1 {
		t.Fatalf("%d online logs left", n)
	}
	if n := len(playerClientOfflineLogs(database, e.pid, 10)); n != 0 {
		t.Fatalf("%d offline logs kept past the limit", n)
	}
	if on, off := storedFiles(t, clientLogDir), storedFiles(t, clientOfflineDir); len(on) != 1 || len(off) != 0 {
		t.Fatalf("files: %v / %v", on, off)
	}

	// Age.
	clientLogPlayerMaxBytes = old
	if _, err := insertClientOffline(database, e.pid, offlineKindLog, "", clientLogMeta{modified: 1}, 1, 1, "nofile"); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`UPDATE client_offline_logs SET uploaded_at=?`, time.Now().AddDate(0, 0, -clientLogKeepDays-1).UTC().Format("2006-01-02 15:04:05")); err != nil {
		t.Fatal(err)
	}
	clientLogPruneMu.Lock()
	pruneClientOffline(database)
	clientLogPruneMu.Unlock()
	if n := len(playerClientOfflineLogs(database, e.pid, 10)); n != 0 {
		t.Fatalf("%d old offline logs kept", n)
	}
}
