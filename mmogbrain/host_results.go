package main

// Results from remote match hosts (package remotehost). Community members run
// those machines, so nothing they send is trusted:
//
//   - a result counts once per player, only from the host that was given the
//     match, only for its members, only after a plausible time (the relay and
//     this file);
//   - the host's event_xp, event_credits and score are thrown away and worked
//     out here from the event counts and the original scoring table;
//   - its fair-play figures are dropped;
//   - anything above the caps, which come from the local host's own history, is
//     held for the operator instead of paid;
//   - every payout is noted (match_host_payouts), so a host's payouts can be
//     taken back.
//
// The local host's results pass the same checks in log-only mode.

import (
	"bytes"
	"database/sql"
	"encoding/json"
	"fmt"
	"math"
	"net/http"
	"net/url"
	"os"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/handlers"
	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/sirupsen/logrus"
)

const (
	// GUESS: the earliest a result is believable, from the match's forming
	// (the shortest seen on the local host, 2026-12: 164 s from ready).
	defaultMinMatchSeconds = 120
	maxMatchSeconds        = 3600
	// GUESS: margins. A cap is hostCapMargin times the highest value the local
	// host reported in this mode in capHistoryDays, at least the floor.
	hostCapMargin  = 1.25
	capHistoryDays = 60
	// GUESS: per minute of the match. Highest local kill rate seen: 5.1.
	killsBase, killsPerMinute   = 5, 6
	eventsBase, eventsPerMinute = 100, 100
)

type hostCaps struct {
	kills, assists, damage, heal, score, xp, waves, havocScore int64
}

// hostCapFloors apply while a mode has little history. GUESS.
var hostCapFloors = hostCaps{kills: 25, assists: 25, damage: 1_200_000, heal: 1_000_000, score: 6000, xp: 30000, waves: 10, havocScore: 6000}

var hostCapCache = struct {
	sync.Mutex
	at   map[string]time.Time
	caps map[string]hostCaps
}{at: map[string]time.Time{}, caps: map[string]hostCaps{}}

func capFrom(max, floor int64) int64 {
	if v := int64(math.Ceil(float64(max) * hostCapMargin)); v > floor {
		return v
	}
	return floor
}

// localCaps are a mode's caps from the local host's own matches.
func localCaps(database *sql.DB, mode string) hostCaps {
	hostCapCache.Lock()
	defer hostCapCache.Unlock()
	if time.Since(hostCapCache.at[mode]) < 10*time.Minute {
		return hostCapCache.caps[mode]
	}
	since := time.Now().UTC().AddDate(0, 0, -capHistoryDays).Format("2006-01-02 15:04:05")
	var m hostCaps
	_ = database.QueryRow(`SELECT COALESCE(MAX(r.kills),0), COALESCE(MAX(r.assists),0), COALESCE(MAX(r.damage),0), COALESCE(MAX(r.xp),0)
		FROM battle_results r JOIN matches m ON m.battle_match_id=r.match_id AND m.battle_match_id<>''
		WHERE m.game_mode=? AND m.host_id='' AND r.created_at>=?`, mode, since).Scan(&m.kills, &m.assists, &m.damage, &m.xp)
	stat := func(name string) (v int64) {
		_ = database.QueryRow(`SELECT COALESCE(MAX(s.value),0) FROM battle_result_stats s
			JOIN matches m ON m.battle_match_id=s.match_id AND m.battle_match_id<>''
			JOIN battle_results r ON r.match_id=s.match_id AND r.user_id=s.user_id
			WHERE s.stat=? AND m.game_mode=? AND m.host_id='' AND r.created_at>=?`, name, mode, since).Scan(&v)
		return v
	}
	m.score, m.heal = stat(statScore), stat(statHealing)
	_ = database.QueryRow(`SELECT COALESCE(MAX(h.waves),0), COALESCE(MAX(h.score),0) FROM havoc_runs h
		JOIN matches m ON m.battle_match_id=h.match_id AND m.battle_match_id<>'' WHERE m.host_id=''`).Scan(&m.waves, &m.havocScore)
	f := hostCapFloors
	c := hostCaps{
		kills: capFrom(m.kills, f.kills), assists: capFrom(m.assists, f.assists), damage: capFrom(m.damage, f.damage),
		heal: capFrom(m.heal, f.heal), score: capFrom(m.score, f.score), xp: capFrom(m.xp, f.xp),
		waves: capFrom(m.waves, f.waves), havocScore: capFrom(m.havocScore, f.havocScore),
	}
	hostCapCache.at[mode], hostCapCache.caps[mode] = time.Now(), c
	return c
}

type hostMatch struct {
	id, mode, hostID string
	created          time.Time
}

func hostMatchInfo(database *sql.DB, battleMatchID string) (hostMatch, bool) {
	var m hostMatch
	var created string
	if database == nil || battleMatchID == "" {
		return m, false
	}
	err := database.QueryRow(`SELECT id, game_mode, host_id, created_at FROM matches WHERE battle_match_id=?`, adminBaseBattleID(battleMatchID)).
		Scan(&m.id, &m.mode, &m.hostID, &created)
	if err != nil {
		return m, false
	}
	m.created, err = time.Parse(time.RFC3339, created)
	return m, err == nil
}

// hostEventReward works out event XP, event credits and score from how often
// each scoring event fired, with the original table's values in the mode. The
// host applies the ship multipliers per event; which ship was flown when is
// not reported, so they are averaged over the ships flown (GUESS).
func hostEventReward(counts map[int]int, mode string, ships []flownShipInfo) (xp, credits, score int64) {
	params := originalScoringParams()
	flag := func(v *int) bool { return v != nil && *v != 0 }
	for ord, n := range counts {
		name := scoringEventIDs[ord]
		if scoringEndOfMatchEvents[name] {
			continue // not given to any host; paid by the end-of-match rules
		}
		row, ok := findOriginalScoringRow(name)
		if !ok {
			continue
		}
		pct := int64(100)
		if params != nil && len(ships) > 0 {
			var sum int64
			for _, s := range ships {
				sum += int64(params.shipEventMultiplierPct(s.tier, s.premium, flag(row.ApplyTierBonus), flag(row.ApplyPremiumMlt)))
			}
			pct = sum / int64(len(ships))
		}
		xp += int64(n) * int64(scoringValueFor(row.EventXP, mode)) * pct / 100
		credits += int64(n) * int64(scoringValueFor(row.EventCredits, mode))
		score += int64(n) * int64(scoringValueFor(row.EventScore, mode))
	}
	ribbons, _ := matchRibbons(counts, mode)
	for name, n := range ribbons {
		if row, ok := findOriginalScoringRow(name); ok && name != "MatchEnd" {
			score += int64(n) * int64(scoringValueFor(row.RibbonScore, mode))
		}
	}
	if params != nil && params.MaxScore > 0 {
		score = min(score, int64(params.MaxScore))
	}
	return xp, credits, score
}

var (
	hostShipID   = regexp.MustCompile(`^[A-Za-z0-9_.-]{1,96}$`)
	hostListText = regexp.MustCompile(`^[A-Za-z0-9_.,:-]*$`)
)

// sanitizeHostReport keeps only what mmogbrain reads from a host's result, in
// bounds. score, event_xp and event_credits are not among them: they are
// worked out here from ev.
func sanitizeHostReport(q url.Values, mode string) (url.Values, map[int]int) {
	out := url.Values{}
	num := func(k string, max int64) {
		v, err := strconv.ParseInt(q.Get(k), 10, 64)
		if err != nil || v < 0 {
			v = 0
		}
		out.Set(k, strconv.FormatInt(min(v, max), 10))
	}
	out.Set("match", q.Get("match"))
	out.Set("pid", protocol.NormalizePlayerPID(q.Get("pid")))
	num("team", 2)
	num("final", 3)
	for _, k := range []string{"kills", "deaths", "assists"} {
		num(k, 100000)
	}
	num("damage", math.MaxInt32)
	num("heal", math.MaxInt32)
	var ships []string
	for _, s := range strings.Split(q.Get("ships"), ",") {
		if s = strings.TrimSpace(s); hostShipID.MatchString(s) && len(ships) < 10 {
			ships = append(ships, s)
		}
	}
	out.Set("ships", strings.Join(ships, ","))
	counts := parseScoringEventCounts(q.Get("ev"))
	var ids []int
	for id := range counts {
		ids = append(ids, id)
	}
	sort.Ints(ids)
	var ev []string
	for _, id := range ids {
		ev = append(ev, fmt.Sprintf("%d.%d", id, counts[id]))
	}
	out.Set("ev", strings.Join(ev, ","))
	for _, k := range []string{"kl", "ct"} {
		if v := q.Get(k); q.Has(k) && len(v) <= 2000 && hostListText.MatchString(v) {
			out.Set(k, v)
		}
	}
	xp, credits, score := hostEventReward(counts, scoringModeCode(mode), flownShipInfos(out.Get("pid"), ships))
	// Always set, also at 0: without event_xp the placeholder formula would pay
	// (more than the table for an empty result).
	out.Set("event_xp", strconv.FormatInt(min(xp, math.MaxInt32), 10))
	out.Set("event_credits", strconv.FormatInt(min(credits, math.MaxInt32), 10))
	out.Set("score", strconv.FormatInt(min(score, math.MaxInt32), 10))
	return out, counts
}

func minMatchSeconds() int {
	if v, err := strconv.Atoi(os.Getenv("DN_HOST_MIN_MATCH_SECONDS")); err == nil && v >= 0 {
		return v
	}
	return defaultMinMatchSeconds
}

// checkHostReport lists why a (sanitized) report is not paid without a look.
func checkHostReport(database *sql.DB, kind string, q url.Values, counts map[int]int, m hostMatch, at time.Time) []string {
	var why []string
	add := func(format string, args ...any) { why = append(why, fmt.Sprintf(format, args...)) }
	match, pid := q.Get("match"), q.Get("pid")
	secs := int(at.Sub(m.created).Seconds())
	minutes := max(0, secs) / 60
	switch {
	case secs < minMatchSeconds():
		add("reported %d s after the match was formed", secs)
	case secs > maxMatchSeconds:
		add("reported %d min after the match was formed", minutes)
	}
	if adminBaseBattleID(match) != match {
		add("a later round on the same host")
	}
	if member, known := battleMatchMember(pid, adminBaseBattleID(match)); known && !member {
		add("not a player of this match")
	}
	caps := localCaps(database, m.mode)
	over := func(key string, cap int64, what string) {
		if v, _ := strconv.ParseInt(q.Get(key), 10, 64); v > cap {
			add("%s %d above %d", what, v, cap)
		}
	}
	if kind == "havoc" {
		if scoringModeCode(m.mode) != havocScoringMode {
			add("a Havoc run for a %s match", m.mode)
		}
		over("waves", min(caps.waves, int64(1+2*(minutes+1))), "waves")
		over("score", caps.havocScore, "score")
		return why
	}
	over("kills", min(caps.kills, int64(killsBase+killsPerMinute*minutes)), "kills")
	over("assists", caps.assists, "assists")
	over("damage", caps.damage, "damage")
	over("heal", caps.heal, "healing")
	over("event_xp", caps.xp, "event XP")
	over("score", caps.score, "score")
	events := 0
	for _, n := range counts {
		events += n
	}
	if limit := eventsBase + eventsPerMinute*minutes; events > limit {
		add("%d scoring events above %d", events, limit)
	}
	// Both sides cannot have won.
	team, _ := strconv.Atoi(q.Get("team"))
	final, _ := strconv.Atoi(q.Get("final"))
	if (team == 1 || team == 2) && (final == 1 || final == 2) {
		var t int
		var outcome string
		if database.QueryRow(`SELECT team, outcome FROM battle_results WHERE match_id=? AND user_id<>? AND team IN (1,2) AND outcome IN ('win','loss') LIMIT 1`,
			match, pid).Scan(&t, &outcome) == nil {
			winner := t
			if outcome == "loss" {
				winner = 3 - t
			}
			if winner != final {
				add("another result of this match names the other side as winner")
			}
		}
	}
	if scoringModeCode(m.mode) == havocScoringMode {
		var n int
		_ = database.QueryRow(`SELECT COUNT(*) FROM match_host_held WHERE match_id=? AND user_id=? AND kind='havoc' AND status<>'released'`, match, pid).Scan(&n)
		if n > 0 {
			add("its Havoc run is held")
		}
	}
	return why
}

// logLocalHostChecks runs the remote hosts' checks on a local result and only
// says what would have been held. Nothing is changed. In the background and
// guarded: the caps take a few hundred ms to read, and neither that nor a
// fault here may touch the payout.
func logLocalHostChecks(kind string, q url.Values) {
	go func() {
		defer func() {
			if r := recover(); r != nil {
				logrus.WithField("panic", r).Error("host validation (log only) failed")
			}
		}()
		checkLocalResult(kind, q)
	}()
}

func checkLocalResult(kind string, q url.Values) {
	database := currentMmogPlayerStateDB()
	match := strings.TrimSpace(q.Get("match"))
	m, ok := hostMatchInfo(database, match)
	if !ok || m.hostID != "" || matchIsCustom(database, match) {
		return
	}
	var clean url.Values
	var counts map[int]int
	if kind == "havoc" {
		clean = sanitizeHavocReport(q)
	} else {
		clean, counts = sanitizeHostReport(q, m.mode)
	}
	if clean.Get("pid") == "" {
		return
	}
	why := checkHostReport(database, kind, clean, counts, m, time.Now())
	// How far this server's own figure is from the local host's, to check the
	// calculation before it is relied on.
	if reported, err := strconv.Atoi(q.Get("event_xp")); err == nil && kind == "result" {
		computed, _ := strconv.Atoi(clean.Get("event_xp"))
		if d := reported - computed; d > max(200, reported/4) || -d > max(200, reported/4) {
			why = append(why, fmt.Sprintf("event XP reported %d, computed %d", reported, computed))
		}
	}
	if len(why) > 0 {
		logrus.WithFields(logrus.Fields{"match": match, "kind": kind, "mode": m.mode, "reasons": why}).
			Info("host validation (log only): would hold this result")
	}
}

func sanitizeHavocReport(q url.Values) url.Values {
	out := url.Values{}
	out.Set("match", q.Get("match"))
	out.Set("pid", protocol.NormalizePlayerPID(q.Get("pid")))
	for _, k := range []string{"score", "waves"} {
		v, err := strconv.ParseInt(q.Get(k), 10, 64)
		if err != nil || v < 0 {
			v = 0
		}
		out.Set(k, strconv.FormatInt(min(v, math.MaxInt32), 10))
	}
	return out
}

// hostPayout is what one remote result granted.
type hostPayout struct {
	fresh                      bool
	credits, freeXP, currentXP int32
	shipXP                     map[int32]int32
	ribbons                    map[string]int32
}

func saveHostPayout(database *sql.DB, hostID, match, pid, kind string, p *hostPayout) {
	if !p.fresh {
		return
	}
	ships, _ := json.Marshal(p.shipXP)
	ribbons, _ := json.Marshal(p.ribbons)
	if _, err := database.Exec(`INSERT INTO match_host_payouts(host_id,match_id,user_id,kind,credits,free_xp,current_xp,ship_xp,ribbons)
		VALUES(?,?,?,?,?,?,?,?,?)`, hostID, match, pid, kind, p.credits, p.freeXP, p.currentXP, string(ships), string(ribbons)); err != nil {
		logrus.WithError(err).WithFields(logrus.Fields{"host": hostID, "match": match, "player": pid}).Error("match hosts: payout not noted")
	}
}

// bufferedReply collects a handler's answer.
type bufferedReply struct {
	header http.Header
	status int
	body   bytes.Buffer
}

func newBufferedReply() *bufferedReply {
	return &bufferedReply{header: http.Header{}, status: http.StatusOK}
}
func (b *bufferedReply) Header() http.Header         { return b.header }
func (b *bufferedReply) Write(p []byte) (int, error) { return b.body.Write(p) }
func (b *bufferedReply) WriteHeader(status int)      { b.status = status }

// hostReportAnswer is what a held report is answered with: the mod shows no
// reward.
const hostReportAnswer = "outcome=unknown\ncredits=0\nxp=0\nnew=false\n"

// remoteHostReport pays, holds or refuses a remote host's result or Havoc run.
// The relay has checked the host, the match and that pid is one of its players.
func remoteHostReport(hostID, battleMatchID, kind string, q url.Values) (int, string, []byte) {
	const text = "text/plain; charset=utf-8"
	database := currentMmogPlayerStateDB()
	if database == nil {
		return http.StatusServiceUnavailable, text, []byte("no database")
	}
	m, ok := hostMatchInfo(database, battleMatchID)
	if !ok || m.hostID != hostID {
		return http.StatusForbidden, text, []byte("not your match")
	}
	var clean url.Values
	var counts map[int]int
	if kind == "havoc" {
		clean = sanitizeHavocReport(q)
	} else {
		clean, counts = sanitizeHostReport(q, m.mode)
	}
	match, pid := clean.Get("match"), clean.Get("pid")
	if member, known := battleMatchMember(pid, battleMatchID); pid == "" || !known || !member {
		return http.StatusForbidden, text, []byte("not a player of this match")
	}
	// Once per player: a second report is answered without reading it further.
	table := map[string]string{"result": "battle_results", "havoc": "havoc_runs"}[kind]
	var done int
	if err := database.QueryRow(`SELECT (SELECT COUNT(*) FROM `+table+` WHERE match_id=? AND user_id=?) +
		(SELECT COUNT(*) FROM match_host_held WHERE match_id=? AND user_id=? AND kind=?)`, match, pid, match, pid, kind).Scan(&done); err != nil {
		return http.StatusInternalServerError, text, []byte("database")
	}
	if done > 0 {
		return http.StatusOK, text, []byte(hostReportAnswer)
	}
	if why := checkHostReport(database, kind, clean, counts, m, time.Now()); len(why) > 0 {
		if _, err := database.Exec(`INSERT OR IGNORE INTO match_host_held(host_id,match_id,user_id,kind,query,reasons) VALUES(?,?,?,?,?,?)`,
			hostID, match, pid, kind, clean.Encode(), strings.Join(why, "; ")); err != nil {
			logrus.WithError(err).Error("match hosts: held result not saved")
			return http.StatusInternalServerError, text, []byte("database")
		}
		logrus.WithFields(logrus.Fields{"host": hostID, "match": match, "player": pid, "kind": kind, "reasons": why}).
			Warn("match hosts: result held for review, not paid")
		return http.StatusOK, text, []byte(hostReportAnswer)
	}
	w := payHostReport(database, hostID, kind, clean, time.Now())
	return w.status, w.header.Get("Content-Type"), w.body.Bytes()
}

func payHostReport(database *sql.DB, hostID, kind string, q url.Values, at time.Time) *bufferedReply {
	w, paid := newBufferedReply(), &hostPayout{}
	if kind == "havoc" {
		payHavocRun(w, q, paid)
	} else {
		payBattleResult(w, q, at, paid)
	}
	saveHostPayout(database, hostID, q.Get("match"), q.Get("pid"), kind, paid)
	return w
}

// decideHeld releases (pays) or rejects a held result.
func decideHeld(database *sql.DB, id int64, release bool, actor string) (hostID string, err error) {
	var kind, query, created string
	if err := database.QueryRow(`SELECT host_id, kind, query, created_at FROM match_host_held WHERE id=? AND status='held'`, id).
		Scan(&hostID, &kind, &query, &created); err != nil {
		return "", fmt.Errorf("no held result %d waiting", id)
	}
	q, err := url.ParseQuery(query)
	if err != nil {
		return hostID, err
	}
	status := "rejected"
	if release {
		status = "released"
	}
	// Decided first, so a second click cannot pay again.
	res, err := database.Exec(`UPDATE match_host_held SET status=?, decided_at=datetime('now'), decided_by=? WHERE id=? AND status='held'`, status, actor, id)
	if err != nil {
		return hostID, err
	}
	if n, _ := res.RowsAffected(); n == 0 {
		return hostID, fmt.Errorf("no held result %d waiting", id)
	}
	if !release {
		return hostID, nil
	}
	at, err := time.Parse("2006-01-02 15:04:05", created)
	if err != nil {
		at = time.Now()
	}
	if w := payHostReport(database, hostID, kind, q, at); w.status != http.StatusOK {
		_, _ = database.Exec(`UPDATE match_host_held SET status='held' WHERE id=?`, id)
		return hostID, fmt.Errorf("not paid: %s", strings.TrimSpace(w.body.String()))
	}
	return hostID, nil
}

// hostUndoLine is what taking back a host's payouts changes for one player.
type hostUndoLine struct {
	PID     string `json:"pid"`
	Name    string `json:"name"`
	Results int    `json:"results"`
	Credits int64  `json:"credits"`
	FreeXP  int64  `json:"free_xp"`
	XP      int64  `json:"xp"`
	ShipXP  int64  `json:"ship_xp"`
	// Short: what was paid and can no longer be taken (already spent); no
	// balance goes below zero.
	CreditsShort int64 `json:"credits_short"`
	FreeXPShort  int64 `json:"free_xp_short"`
}

type payoutRow struct {
	id                         int64
	match, pid, kind           string
	credits, freeXP, currentXP int64
	ships                      map[int32]int64
	ribbons                    map[string]int64
}

// undoHostPayouts previews (apply false) or takes back everything a host's
// results paid between from and to ("YYYY-MM-DD HH:MM:SS" UTC, "" = open):
// credits, XP, ship XP, ribbons, statistics and Havoc claims.
func undoHostPayouts(database *sql.DB, hostID, from, to string, apply bool) ([]hostUndoLine, error) {
	if to == "" {
		to = "9999"
	}
	tx, err := database.Begin()
	if err != nil {
		return nil, err
	}
	defer func() { _ = tx.Rollback() }()
	rows, err := tx.Query(`SELECT id, match_id, user_id, kind, credits, free_xp, current_xp, ship_xp, ribbons FROM match_host_payouts
		WHERE host_id=? AND undone_at='' AND created_at>=? AND created_at<=? ORDER BY id`, hostID, from, to)
	if err != nil {
		return nil, err
	}
	var payouts []payoutRow
	for rows.Next() {
		var p payoutRow
		var ships, ribbons string
		if err := rows.Scan(&p.id, &p.match, &p.pid, &p.kind, &p.credits, &p.freeXP, &p.currentXP, &ships, &ribbons); err != nil {
			_ = rows.Close()
			return nil, err
		}
		_ = json.Unmarshal([]byte(ships), &p.ships)
		_ = json.Unmarshal([]byte(ribbons), &p.ribbons)
		payouts = append(payouts, p)
	}
	_ = rows.Close()
	if err := rows.Err(); err != nil {
		return nil, err
	}

	byPID := map[string]*hostUndoLine{}
	var order []string
	for _, p := range payouts {
		l := byPID[p.pid]
		if l == nil {
			l = &hostUndoLine{PID: p.pid}
			byPID[p.pid], order = l, append(order, p.pid)
		}
		l.Results++
		l.Credits += p.credits
		l.FreeXP += p.freeXP
		l.XP += p.currentXP
		for _, v := range p.ships {
			l.ShipXP += v
		}
	}
	out := []hostUndoLine{}
	for _, pid := range order {
		l := byPID[pid]
		var credits, freeXP, currentXP, rank, rankXP int64
		if err := tx.QueryRow(`SELECT soft_currency, free_xp, current_xp, current_rank, rank_xp, COALESCE(display_name,'') FROM player_state WHERE user_id=?`, pid).
			Scan(&credits, &freeXP, &currentXP, &rank, &rankXP, &l.Name); err != nil {
			return nil, fmt.Errorf("player %s: %w", pid, err)
		}
		l.CreditsShort, l.FreeXPShort = max(0, l.Credits-credits), max(0, l.FreeXP-freeXP)
		out = append(out, *l)
		if !apply {
			continue
		}
		rankXP -= l.XP
		for rankXP < 0 && rank > 1 {
			rank--
			rankXP += int64(handlers.RankXPThreshold(int32(rank + 1)))
		}
		if _, err := tx.Exec(`UPDATE player_state SET soft_currency=MAX(0,soft_currency-?), free_xp=MAX(0,free_xp-?),
			current_xp=MAX(0,current_xp-?), current_rank=?, rank_xp=?, updated_at=datetime('now') WHERE user_id=?`,
			l.Credits, l.FreeXP, l.XP, rank, max(0, rankXP), pid); err != nil {
			return nil, err
		}
	}
	if !apply {
		return out, nil
	}
	exec := func(query string, args ...any) error {
		_, err := tx.Exec(query, args...)
		return err
	}
	for _, p := range payouts {
		for ship, v := range p.ships {
			if err := exec(`UPDATE player_ship_xp SET xp=MAX(0,xp-?), updated_at=datetime('now') WHERE user_id=? AND ship_id=?`, v, p.pid, ship); err != nil {
				return nil, err
			}
		}
		for name, n := range p.ribbons {
			if err := exec(`UPDATE player_ribbons SET count=MAX(0,count-?) WHERE user_id=? AND ribbon_type=?`, n, p.pid, name); err != nil {
				return nil, err
			}
		}
		var err error
		if p.kind == "havoc" {
			if err = exec(`DELETE FROM havoc_runs WHERE match_id=? AND user_id=?`, p.match, p.pid); err == nil {
				err = exec(`DELETE FROM havoc_reward_claims WHERE match_id=? AND user_id=?`, p.match, p.pid)
			}
		} else {
			// The row stays (it is what stops a second payment) but counts for
			// nothing.
			if err = exec(`UPDATE battle_results SET outcome='undone', kills=0, deaths=0, assists=0, damage=0, credits=0, xp=0
				WHERE match_id=? AND user_id=?`, p.match, p.pid); err == nil {
				err = exec(`DELETE FROM battle_result_stats WHERE match_id=? AND user_id=?`, p.match, p.pid)
			}
		}
		if err != nil {
			return nil, err
		}
		if err := exec(`UPDATE match_host_payouts SET undone_at=datetime('now') WHERE id=?`, p.id); err != nil {
			return nil, err
		}
	}
	return out, tx.Commit()
}

// hostTelemetryFlag is a paid result the player's own client does not confirm.
type hostTelemetryFlag struct {
	Match  string `json:"match"`
	PID    string `json:"pid"`
	Name   string `json:"name"`
	Paid   int64  `json:"paid"`
	Client int64  `json:"client"` // -1: the client sent no reward record
	At     string `json:"at"`
}

// clientCredits is the credit total of a client's reward record: every line
// but the breakdown of Scoring, Rank Up and Quest (rewardPools).
func clientCredits(fields string) (int64, bool) {
	var list []struct {
		N string `json:"n"`
		V any    `json:"v"`
	}
	if json.Unmarshal([]byte(fields), &list) != nil {
		return 0, false
	}
	var total, amount int64
	found := false
	for _, f := range list {
		switch f.N {
		case "Amount":
			v, _ := f.V.(float64)
			amount = int64(v)
		case "Source":
			switch s, _ := f.V.(string); s {
			case "ScoringBase", "ScoringPerformance", "RankUp", "Quest":
			default:
				total += amount
				found = true
			}
		}
	}
	return total, found
}

// hostTelemetry compares a host's recent payouts with what the players'
// clients recorded (client_telemetry). Payouts of the last 15 minutes are left
// out: the client may not have reported yet.
func hostTelemetry(database *sql.DB, hostID string) (checked int, flags []hostTelemetryFlag) {
	flags = []hostTelemetryFlag{}
	rows, err := database.Query(`SELECT p.match_id, p.user_id, p.credits, p.created_at, COALESCE(ps.display_name,''),
		COALESCE((SELECT t.fields FROM client_telemetry t WHERE t.battle_id=p.match_id AND t.user_id=p.user_id
			AND t.rt='YA_AnalyticsReceiveCreditsEvent' ORDER BY t.id DESC LIMIT 1),'')
		FROM match_host_payouts p LEFT JOIN player_state ps ON ps.user_id=p.user_id
		WHERE p.host_id=? AND p.kind='result' AND p.undone_at='' AND p.created_at <= datetime('now','-15 minutes')
		  AND p.created_at >= datetime('now','-30 days')
		ORDER BY p.id DESC LIMIT 200`, hostID)
	if err != nil {
		return 0, flags
	}
	defer func() { _ = rows.Close() }()
	for rows.Next() {
		var f hostTelemetryFlag
		var fields string
		if rows.Scan(&f.Match, &f.PID, &f.Paid, &f.At, &f.Name, &fields) != nil {
			continue
		}
		checked++
		client, ok := clientCredits(fields)
		switch {
		case !ok && f.Paid > 0:
			f.Client = -1
		case ok && (client-f.Paid > max(5, f.Paid/100) || f.Paid-client > max(5, f.Paid/100)):
			f.Client = client
		default:
			continue
		}
		flags = append(flags, f)
	}
	return checked, flags
}
