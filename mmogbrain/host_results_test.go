package main

import (
	"database/sql"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/remotehost"
)

const (
	hostTestA      = "0123456789abcdef0123456789abcdef"
	hostTestB      = "fedcba9876543210fedcba9876543210"
	hostTestHost   = "host000000000001"
	hostTestOwner  = "cccccccccccccccccccccccccccccccc"
	hostTestOthers = "99999999999999999999999999999999"
)

func hostTestMatch(t *testing.T, database *sql.DB, matchID, mode, hostID string, age time.Duration) {
	t.Helper()
	if _, err := database.Exec(`INSERT INTO matches(id,game_mode,map,server_ip,server_port,status,created_at,battle_match_id,fleet_type,host_id)
		VALUES(?,?,?,?,?,?,?,?,1,?)`, "m-"+matchID, mode, "Highlands", "192.0.2.1", 7800, "active",
		time.Now().Add(-age).UTC().Format(time.RFC3339), matchID, hostID); err != nil {
		t.Fatal(err)
	}
	for i, pid := range []string{hostTestA, hostTestB} {
		if _, err := database.Exec(`INSERT INTO match_slots(match_id,user_id,team) VALUES(?,?,?)`, "m-"+matchID, pid, i+1); err != nil {
			t.Fatal(err)
		}
	}
}

func hostTestDB(t *testing.T) *sql.DB {
	t.Helper()
	t.Setenv("DN_DAILY_CONTRACTS", "0")
	database := useTempMmogPlayerStateDB(t)
	for _, pid := range []string{hostTestA, hostTestB} {
		if err := seedMmogPlayerState(database, pid); err != nil {
			t.Fatal(err)
		}
	}
	hostCapCache.Lock()
	hostCapCache.at, hostCapCache.caps = map[string]time.Time{}, map[string]hostCaps{}
	hostCapCache.Unlock()
	return database
}

func hostTestCredits(t *testing.T, database *sql.DB, pid string) (credits, freeXP, rankXP int64) {
	t.Helper()
	if err := database.QueryRow(`SELECT soft_currency, free_xp, current_xp FROM player_state WHERE user_id=?`, pid).Scan(&credits, &freeXP, &rankXP); err != nil {
		t.Fatal(err)
	}
	return
}

func hostTestReport(match, pid string, team int, extra string) url.Values {
	ord, _ := scoringEventOrdinal("CaptainKill_SameTier")
	q, _ := url.ParseQuery(fmt.Sprintf("match=%s&pid=%s&team=%d&final=1&kills=3&deaths=1&assists=2&damage=50000&ev=%d.3", match, pid, team, ord) + extra)
	return q
}

func hostTestHeld(t *testing.T, database *sql.DB, match string) (n int, reasons string) {
	t.Helper()
	_ = database.QueryRow(`SELECT COUNT(*), COALESCE(MAX(reasons),'') FROM match_host_held WHERE match_id=?`, match).Scan(&n, &reasons)
	return
}

func TestRemoteHostReport(t *testing.T) {
	database := hostTestDB(t)
	hostTestMatch(t, database, "R1", "TDM", hostTestHost, 10*time.Minute)
	before, _, _ := hostTestCredits(t, database, hostTestA)

	report := hostTestReport("R1", hostTestA, 1, "&event_credits=999999&event_xp=999999&score=999999&chk_flags=speed")
	if status, _, _ := remoteHostReport("another-host", "R1", "result", report); status != http.StatusForbidden {
		t.Fatalf("another host: %d", status)
	}
	if status, _, _ := remoteHostReport(hostTestHost, "R1", "result", hostTestReport("R1", hostTestOthers, 1, "")); status != http.StatusForbidden {
		t.Fatalf("a player of no match: %d", status)
	}
	status, _, body := remoteHostReport(hostTestHost, "R1", "result", report)
	if status != http.StatusOK || !strings.Contains(string(body), "new=true") {
		t.Fatalf("%d %s", status, body)
	}
	if n, why := hostTestHeld(t, database, "R1"); n != 0 {
		t.Fatalf("held: %s", why)
	}
	after, _, _ := hostTestCredits(t, database, hostTestA)
	paid := after - before
	if paid <= 0 || paid >= 100000 {
		t.Fatalf("paid %d credits: the host's own figures must not count", paid)
	}
	var score, flags int
	_ = database.QueryRow(`SELECT COALESCE(SUM(value),0) FROM battle_result_stats WHERE match_id='R1' AND stat=?`, statScore).Scan(&score)
	_ = database.QueryRow(`SELECT COUNT(*) FROM battle_result_stats WHERE match_id='R1' AND stat LIKE 'check%'`).Scan(&flags)
	if score >= 999999 || flags != 0 {
		t.Fatalf("score %d, %d fair-play figures from the host", score, flags)
	}
	// A second report grants nothing.
	_, _, body = remoteHostReport(hostTestHost, "R1", "result", report)
	if again, _, _ := hostTestCredits(t, database, hostTestA); again != after || !strings.Contains(string(body), "new=false") {
		t.Fatalf("paid twice: %d then %d", after, again)
	}
}

func TestRemoteHostReportHeldReleasedRejected(t *testing.T) {
	database := hostTestDB(t)
	hostTestMatch(t, database, "EARLY", "TDM", hostTestHost, 10*time.Second)
	hostTestMatch(t, database, "BIG", "TDM", hostTestHost, 10*time.Minute)
	hostTestMatch(t, database, "SIDES", "TDM", hostTestHost, 10*time.Minute)
	before, _, _ := hostTestCredits(t, database, hostTestA)

	remoteHostReport(hostTestHost, "EARLY", "result", hostTestReport("EARLY", hostTestA, 1, ""))
	big := hostTestReport("BIG", hostTestA, 1, "")
	big.Set("kills", "400")
	big.Set("damage", "900000000")
	remoteHostReport(hostTestHost, "BIG", "result", big)
	for _, m := range []string{"EARLY", "BIG"} {
		if n, _ := hostTestHeld(t, database, m); n != 1 {
			t.Fatalf("%s: %d held", m, n)
		}
	}
	if now, _, _ := hostTestCredits(t, database, hostTestA); now != before {
		t.Fatal("a held result was paid")
	}
	// The other team cannot also have won.
	remoteHostReport(hostTestHost, "SIDES", "result", hostTestReport("SIDES", hostTestA, 1, ""))
	two := hostTestReport("SIDES", hostTestB, 2, "")
	two.Set("final", "2")
	remoteHostReport(hostTestHost, "SIDES", "result", two)
	if _, why := hostTestHeld(t, database, "SIDES"); !strings.Contains(why, "winner") {
		t.Fatalf("two winners: %q", why)
	}

	id := func(match string) (v int64) {
		_ = database.QueryRow(`SELECT id FROM match_host_held WHERE match_id=?`, match).Scan(&v)
		return
	}
	start, _, _ := hostTestCredits(t, database, hostTestA)
	if _, err := decideHeld(database, id("BIG"), false, "test"); err != nil {
		t.Fatal(err)
	}
	if now, _, _ := hostTestCredits(t, database, hostTestA); now != start {
		t.Fatal("a rejected result was paid")
	}
	if _, err := decideHeld(database, id("EARLY"), true, "test"); err != nil {
		t.Fatal(err)
	}
	released, _, _ := hostTestCredits(t, database, hostTestA)
	if released <= start {
		t.Fatal("a released result was not paid")
	}
	if _, err := decideHeld(database, id("EARLY"), true, "test"); err == nil {
		t.Fatal("released twice")
	}
	// A rejected result cannot be sent again.
	remoteHostReport(hostTestHost, "BIG", "result", hostTestReport("BIG", hostTestA, 1, ""))
	if now, _, _ := hostTestCredits(t, database, hostTestA); now != released {
		t.Fatal("a rejected result was paid on a second report")
	}
}

func TestUndoHostPayouts(t *testing.T) {
	database := hostTestDB(t)
	hostTestMatch(t, database, "U1", "TDM", hostTestHost, 10*time.Minute)
	c0, f0, r0 := hostTestCredits(t, database, hostTestA)
	remoteHostReport(hostTestHost, "U1", "result", hostTestReport("U1", hostTestA, 1, ""))
	c1, f1, r1 := hostTestCredits(t, database, hostTestA)
	if c1 <= c0 {
		t.Fatal("not paid")
	}
	lines, err := undoHostPayouts(database, hostTestHost, "", "", false)
	if err != nil || len(lines) != 1 || lines[0].Credits != c1-c0 {
		t.Fatalf("preview %+v %v", lines, err)
	}
	if c, _, _ := hostTestCredits(t, database, hostTestA); c != c1 {
		t.Fatal("a preview changed the balance")
	}
	if _, err := undoHostPayouts(database, hostTestHost, "", "", true); err != nil {
		t.Fatal(err)
	}
	if c, f, r := hostTestCredits(t, database, hostTestA); c != c0 || f != f0 || r != r0 {
		t.Fatalf("after undo %d/%d/%d, want %d/%d/%d (paid %d/%d/%d)", c, f, r, c0, f0, r0, c1, f1, r1)
	}
	if lines, _ = undoHostPayouts(database, hostTestHost, "", "", true); len(lines) != 0 {
		t.Fatalf("undone twice: %+v", lines)
	}

	// Spent money is not taken below zero.
	hostTestMatch(t, database, "U2", "TDM", hostTestHost, 10*time.Minute)
	remoteHostReport(hostTestHost, "U2", "result", hostTestReport("U2", hostTestA, 1, ""))
	if _, err := database.Exec(`UPDATE player_state SET soft_currency=1, free_xp=0 WHERE user_id=?`, hostTestA); err != nil {
		t.Fatal(err)
	}
	lines, err = undoHostPayouts(database, hostTestHost, "", "", true)
	if err != nil || len(lines) != 1 || lines[0].CreditsShort != lines[0].Credits-1 {
		t.Fatalf("%+v %v", lines, err)
	}
	if c, f, _ := hostTestCredits(t, database, hostTestA); c != 0 || f != 0 {
		t.Fatalf("below zero or not taken: %d %d", c, f)
	}
}

// The local host is paid as before, whatever the checks would say.
func TestLocalHostChecksOnlyLog(t *testing.T) {
	database := hostTestDB(t)
	hostTestMatch(t, database, "L1", "TDM", "", 5*time.Second)
	before, _, _ := hostTestCredits(t, database, hostTestA)
	req := httptest.NewRequest(http.MethodGet, "/battle/result?match=L1&pid="+hostTestA+"&team=1&final=1&kills=400&event_xp=5000&event_credits="+strconv.Itoa(4321), nil)
	req.RemoteAddr = "127.0.0.1:5000"
	rec := httptest.NewRecorder()
	battleResultHandler(rec, req)
	after, _, _ := hostTestCredits(t, database, hostTestA)
	if rec.Code != http.StatusOK || after-before < 4321 {
		t.Fatalf("%d, paid %d", rec.Code, after-before)
	}
	if n, _ := hostTestHeld(t, database, "L1"); n != 0 {
		t.Fatal("a local result was held")
	}
}

func TestHostBattleAnswersOnlyListedPaths(t *testing.T) {
	hostTestDB(t)
	ref := remotehost.OrderRef{HostID: hostTestHost, BattleMatchID: "none"}
	if status, _, _ := hostBattle(ref, "/battle/tune", ""); status != http.StatusOK {
		t.Fatalf("tune: %d", status)
	}
	if status, _, _ := hostBattle(ref, "/admin/api/players", ""); status != http.StatusNotFound {
		t.Fatalf("admin: %d", status)
	}
}

func TestAdminHostsFlow(t *testing.T) {
	database, r := adminModSeed(t)
	saved := remoteHosts
	remoteHosts = newRemoteHosts([]byte("test-secret"), t.TempDir(), nil)
	t.Cleanup(func() { remoteHosts = saved })
	if _, err := database.Exec(`INSERT INTO match_hosts(id,pubkey,owner,state,requested_at,info,ip) VALUES(?,?,?,'pending',?,'{}','192.0.2.7')`,
		hostTestHost, "k", adminTestPID, time.Now().UTC().Format("2006-01-02 15:04:05")); err != nil {
		t.Fatal(err)
	}
	ok := func(rec *httptest.ResponseRecorder, what string) string {
		t.Helper()
		if rec.Code != 200 {
			t.Fatalf("%s: %d %s", what, rec.Code, rec.Body.String())
		}
		return rec.Body.String()
	}
	if body := ok(adminGet(r, "/admin/api/hosts", "test-admin-key"), "list"); !strings.Contains(body, `"requests":1`) {
		t.Fatal(body)
	}
	ok(adminGet(r, "/admin/api/hosts/"+hostTestHost, "test-admin-key"), "detail")
	base := "/admin/api/hosts/" + hostTestHost
	if rec := adminPost(r, base, "test-admin-key", `{"action":"resume"}`); rec.Code != 400 {
		t.Fatalf("resume a pending host: %d", rec.Code)
	}
	ok(adminPost(r, base, "test-admin-key", `{"action":"approve"}`), "approve")
	ok(adminPost(r, base, "test-admin-key", `{"action":"limit","value":3}`), "limit")
	ok(adminPost(r, base, "test-admin-key", `{"action":"drain"}`), "drain")
	h, err := remotehost.Get(database, hostTestHost)
	if err != nil || h.State != remotehost.StateTrial || h.ApprovedIP != "192.0.2.7" || h.MaxMatches != 3 || !h.Draining {
		t.Fatalf("%+v %v", h, err)
	}
	if n := adminAuditCount(t, database, "match host approve"); n != 1 {
		t.Fatalf("%d audit rows", n)
	}
	ok(adminPost(r, "/admin/api/hosts-policy", "test-admin-key", `{"policy":"prefer"}`), "policy")
	if !remoteHosts.Prefer() {
		t.Fatal("policy not stored")
	}
	ok(adminPost(r, base+"/undo", "test-admin-key", `{"from":"2026-01-01","apply":false}`), "undo preview")
	if rec := adminGet(r, "/admin/api/hosts", "wrong"); rec.Code != 403 {
		t.Fatalf("no key: %d", rec.Code)
	}
}

// The travel address carries the permanent id on the local host and the
// match's own id on a remote one.
func TestConnectPlayerID(t *testing.T) {
	database := hostTestDB(t)
	hostTestMatch(t, database, "C1", "TDM", "", time.Minute)
	hostTestMatch(t, database, "C2", "TDM", hostTestHost, time.Minute)
	if _, err := database.Exec(`INSERT INTO match_host_aliases(battle_match_id,user_id,alias) VALUES('C2',?,'abababababababababababababababab')`, hostTestA); err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct{ match, pid, want string }{
		{"m-C1", hostTestA, hostTestA},
		{"m-C2", hostTestA, "abababababababababababababababab"},
		{"m-C2", hostTestB, strings.Repeat("0", 32)}, // no id made: nobody's, never the permanent one
		{"", hostTestA, hostTestA},
	} {
		if got := connectPlayerID(c.match, c.pid); got != c.want {
			t.Errorf("%q %s: %s, want %s", c.match, c.pid[:4], got, c.want)
		}
	}
}

func TestRemoteHavocRun(t *testing.T) {
	database := hostTestDB(t)
	hostTestMatch(t, database, "H1", "Havoc", hostTestHost, 10*time.Minute)
	hostTestMatch(t, database, "H2", "Havoc", hostTestHost, 10*time.Minute)
	run := func(match, score, waves string) {
		status, _, body := remoteHostReport(hostTestHost, match, "havoc", url.Values{
			"match": {match}, "pid": {hostTestA}, "score": {score}, "waves": {waves}})
		if status != http.StatusOK {
			t.Fatalf("%s: %d %s", match, status, body)
		}
	}
	runs := func() (n int) {
		_ = database.QueryRow(`SELECT COUNT(*) FROM havoc_runs WHERE user_id=?`, hostTestA).Scan(&n)
		return
	}
	run("H1", "3000", "4")
	run("H1", "5000", "4")
	if runs() != 1 {
		t.Fatalf("%d runs recorded", runs())
	}
	if n, why := hostTestHeld(t, database, "H1"); n != 0 {
		t.Fatalf("held: %s", why)
	}
	run("H2", "900000", "99")
	if n, why := hostTestHeld(t, database, "H2"); n != 1 || !strings.Contains(why, "waves") || !strings.Contains(why, "score") {
		t.Fatalf("%d held: %s", n, why)
	}
	if runs() != 1 {
		t.Fatal("a held run was recorded")
	}
}
