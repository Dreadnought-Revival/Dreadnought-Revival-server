package main

// Dashboard page "Match hosts": community-run battle servers (package
// remotehost): requests to approve, the hosts, what the server measured and
// what a host only reports about itself, held results and taking back payouts.
// Admins only.

import (
	"database/sql"
	"encoding/json"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/remotehost"
	"github.com/gorilla/mux"
)

func init() { adminRegisterAPI(registerAdminHosts) }

func registerAdminHosts(api *mux.Router) {
	api.HandleFunc("/hosts", adminAPIHosts).Methods(http.MethodGet)
	api.HandleFunc("/hosts-policy", adminAPIHostsPolicy).Methods(http.MethodPost)
	api.HandleFunc("/hosts/held/{id}", adminAPIHostHeld).Methods(http.MethodPost)
	api.HandleFunc("/hosts/{id}", adminAPIHost).Methods(http.MethodGet)
	api.HandleFunc("/hosts/{id}", adminAPIHostAction).Methods(http.MethodPost)
	api.HandleFunc("/hosts/{id}/undo", adminAPIHostUndo).Methods(http.MethodPost)
}

type adminHostRow struct {
	remotehost.Host
	Live    remotehost.Live `json:"live"`
	FilesOK bool            `json:"files_ok"`
	Held    int             `json:"held"`
	Matches int             `json:"matches"`
}

func adminHostRowFor(database *sql.DB, h remotehost.Host) adminHostRow {
	row := adminHostRow{Host: h}
	if remoteHosts != nil {
		row.Live = remoteHosts.Live(h.ID)
		row.FilesOK = remoteHosts.FilesOK(h.Info)
	}
	_ = database.QueryRow(`SELECT COUNT(*) FROM match_host_held WHERE host_id=? AND status='held'`, h.ID).Scan(&row.Held)
	_ = database.QueryRow(`SELECT COUNT(*) FROM matches WHERE host_id=?`, h.ID).Scan(&row.Matches)
	return row
}

type adminHeldRow struct {
	ID      int64             `json:"id"`
	Host    string            `json:"host"`
	Match   string            `json:"match"`
	PID     string            `json:"pid"`
	Name    string            `json:"name"`
	Kind    string            `json:"kind"`
	Reasons string            `json:"reasons"`
	Values  map[string]string `json:"values"`
	Status  string            `json:"status"`
	At      string            `json:"at"`
	By      string            `json:"by"`
}

// adminHeldRows lists held results: waiting ones of every host (hostID ""), or
// the last 50 of one host.
func adminHeldRows(database *sql.DB, hostID string) []adminHeldRow {
	out := []adminHeldRow{}
	query := `SELECT h.id, h.host_id, h.match_id, h.user_id, COALESCE(p.display_name,''), h.kind, h.reasons, h.query, h.status, h.created_at, h.decided_by
		FROM match_host_held h LEFT JOIN player_state p ON p.user_id=h.user_id WHERE `
	arg := "held"
	if hostID == "" {
		query += `h.status=?`
	} else {
		query += `h.host_id=?`
		arg = hostID
	}
	rows, err := database.Query(query+` ORDER BY h.id DESC LIMIT 50`, arg)
	if err != nil {
		return out
	}
	defer func() { _ = rows.Close() }()
	for rows.Next() {
		var r adminHeldRow
		var raw string
		if rows.Scan(&r.ID, &r.Host, &r.Match, &r.PID, &r.Name, &r.Kind, &r.Reasons, &raw, &r.Status, &r.At, &r.By) != nil {
			continue
		}
		q, _ := url.ParseQuery(raw)
		r.Values = map[string]string{}
		for _, k := range []string{"final", "kills", "assists", "damage", "heal", "score", "event_xp", "event_credits", "waves"} {
			if q.Has(k) {
				r.Values[k] = q.Get(k)
			}
		}
		out = append(out, r)
	}
	return out
}

// GET /admin/api/hosts
func adminAPIHosts(w http.ResponseWriter, _ *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil || remoteHosts == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "match hosts are not set up")
		return
	}
	remotehost.ExpireRequests(database, time.Now())
	hosts, err := remotehost.List(database)
	if err != nil {
		writeAdminError(w, http.StatusInternalServerError, err.Error())
		return
	}
	rows := []adminHostRow{}
	for _, h := range hosts {
		rows = append(rows, adminHostRowFor(database, h))
	}
	var policy string
	_ = database.QueryRow(`SELECT value FROM server_flags WHERE name=?`, remotehost.PolicyFlag).Scan(&policy)
	if policy == "" {
		policy = "overflow"
	}
	writeAdminJSON(w, map[string]any{
		"hosts":    rows,
		"requests": remotehost.OpenRequests(database),
		"policy":   policy,
		"files":    remoteHosts.FilesDigest(),
		"held":     adminHeldRows(database, ""),
	})
}

// adminHostOwner is what the server itself knows about a host's owner.
func adminHostOwner(database *sql.DB, pid, account, hostID string) map[string]any {
	name := adminPlayerName(pid)
	if name == "" || name == "?" {
		name = account // never been in the game: the account name
	}
	o := map[string]any{"pid": pid, "name": name, "banned": adminPlayerBanned(pid)}
	var created, lastSeen string
	var matches, flagged int
	_ = database.QueryRow(`SELECT COALESCE(created_at,''), COALESCE(last_seen,'') FROM player_state WHERE user_id=?`, pid).Scan(&created, &lastSeen)
	_ = database.QueryRow(`SELECT COUNT(*) FROM battle_results WHERE user_id=?`, pid).Scan(&matches)
	_ = database.QueryRow(`SELECT COUNT(DISTINCT match_id) FROM battle_result_stats WHERE user_id=? AND stat LIKE 'check\_flag\_%' ESCAPE '\'`, pid).Scan(&flagged)
	o["created_at"], o["last_seen"], o["matches"], o["fair_play_flagged"] = created, lastSeen, matches, flagged
	others := []map[string]any{}
	rows, err := database.Query(`SELECT id, state, requested_at, decided_at, decided_by, note FROM match_hosts WHERE owner=? AND id<>? ORDER BY requested_at DESC`, pid, hostID)
	if err == nil {
		for rows.Next() {
			var id, state, req, dec, by, note string
			if rows.Scan(&id, &state, &req, &dec, &by, &note) == nil {
				others = append(others, map[string]any{"id": id, "state": state, "requested_at": req, "decided_at": dec, "decided_by": by, "note": note})
			}
		}
		_ = rows.Close()
	}
	o["other_hosts"] = others
	// Earlier requests of this very host are in the audit log.
	history := []map[string]any{}
	rows, err = database.Query(`SELECT created_at, actor, action, details FROM admin_audit WHERE target=? ORDER BY id DESC LIMIT 40`, hostID)
	if err == nil {
		for rows.Next() {
			var at, actor, action, details string
			if rows.Scan(&at, &actor, &action, &details) == nil {
				history = append(history, map[string]any{"at": at, "actor": actor, "action": action, "details": details})
			}
		}
		_ = rows.Close()
	}
	o["history"] = history
	return o
}

// GET /admin/api/hosts/{id}
func adminAPIHost(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil || remoteHosts == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "match hosts are not set up")
		return
	}
	id := mux.Vars(r)["id"]
	h, err := remotehost.Get(database, id)
	if err != nil {
		writeAdminError(w, http.StatusNotFound, "no such host")
		return
	}
	matches := []map[string]any{}
	rows, err := database.Query(`SELECT id, game_mode, map, status, created_at, host_trial FROM matches WHERE host_id=? ORDER BY created_at DESC LIMIT 30`, id)
	if err == nil {
		for rows.Next() {
			var mid, mode, mapName, status, created string
			var trial bool
			if rows.Scan(&mid, &mode, &mapName, &status, &created, &trial) == nil {
				matches = append(matches, map[string]any{"id": mid, "mode": mode, "map": mapName, "status": status, "created_at": created, "trial": trial})
			}
		}
		_ = rows.Close()
	}
	var paidResults, paidCredits int64
	_ = database.QueryRow(`SELECT COUNT(*), COALESCE(SUM(credits),0) FROM match_host_payouts WHERE host_id=? AND undone_at=''`, id).Scan(&paidResults, &paidCredits)
	checked, flags := hostTelemetry(database, id)
	writeAdminJSON(w, map[string]any{
		"host":        adminHostRowFor(database, h),
		"owner":       adminHostOwner(database, h.Owner, h.OwnerName, h.ID),
		"published":   remoteHosts.FilesDigest(),
		"matches":     matches,
		"paid":        map[string]int64{"results": paidResults, "credits": paidCredits},
		"held":        adminHeldRows(database, id),
		"telemetry":   map[string]any{"checked": checked, "mismatches": flags},
		"trial_limit": remotehost.TrialLimit,
	})
}

// POST /admin/api/hosts/{id} {"action": ..., "value": ...}
func adminAPIHostAction(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil || remoteHosts == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "match hosts are not set up")
		return
	}
	id := mux.Vars(r)["id"]
	var req struct {
		Action string `json:"action"`
		Value  int    `json:"value"`
		Note   string `json:"note"`
	}
	if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, 4096)).Decode(&req); err != nil {
		writeAdminError(w, http.StatusBadRequest, "bad request")
		return
	}
	remotehost.ExpireRequests(database, time.Now())
	h, err := remotehost.Get(database, id)
	if err != nil {
		writeAdminError(w, http.StatusNotFound, "no such host")
		return
	}
	details := map[string]any{"owner": h.Owner, "state": h.State}
	exec := func(query string, args ...any) bool {
		if _, err := database.Exec(query, args...); err != nil {
			writeAdminError(w, http.StatusInternalServerError, err.Error())
			return false
		}
		return true
	}
	switch req.Action {
	case "limit":
		if req.Value < 0 || req.Value > 100 {
			writeAdminError(w, http.StatusBadRequest, "the limit is 0 (default) to 100")
			return
		}
		if !exec(`UPDATE match_hosts SET max_matches=? WHERE id=?`, req.Value, id) {
			return
		}
		details["limit"] = req.Value
	case "drain", "undrain":
		if !exec(`UPDATE match_hosts SET draining=? WHERE id=?`, req.Action == "drain", id) {
			return
		}
	case "operator_run", "community_run":
		if !exec(`UPDATE match_hosts SET operator_run=? WHERE id=?`, req.Action == "operator_run", id) {
			return
		}
	case "stop":
		remoteHosts.StopHost(id)
	case "probe":
		remoteHosts.ProbeNow(id)
	case "note":
		note := req.Note
		if len(note) > 500 {
			note = strings.ToValidUTF8(note[:500], "")
		}
		if !exec(`UPDATE match_hosts SET note=? WHERE id=?`, note, id) {
			return
		}
	default:
		next, err := remotehost.NextState(h.State, h.PausedFrom, req.Action)
		if err != nil {
			writeAdminError(w, http.StatusBadRequest, err.Error())
			return
		}
		pausedFrom, reason := "", ""
		if next == remotehost.StatePaused {
			pausedFrom, reason = h.State, "paused by the operator"
		}
		if !exec(`UPDATE match_hosts SET state=?, paused_from=?, pause_reason=?, decided_at=datetime('now'), decided_by=? WHERE id=?`,
			next, pausedFrom, reason, staffFromRequest(r).label(), id) {
			return
		}
		switch req.Action {
		case remotehost.ActionApprove, remotehost.ActionResume, remotehost.ActionTrust:
			// What the operator saw is what is approved.
			if !exec(`UPDATE match_hosts SET approved_ip=ip, approved_hw=?, approved_files=?, changed='' WHERE id=?`,
				remotehost.Hardware(h.Info), h.Info.Files.Digest, id) {
				return
			}
			details["address"], details["machine"] = h.IP, remotehost.Hardware(h.Info)
			remoteHosts.ProbeNow(id)
		case remotehost.ActionRefuse, remotehost.ActionBlock:
			remoteHosts.StopHost(id)
		}
		details["new_state"] = next
	}
	adminAudit(database, r, "match host "+strings.ReplaceAll(req.Action, "_", " "), id, details)
	writeAdminJSON(w, map[string]any{"ok": true})
}

// POST /admin/api/hosts-policy {"policy": "overflow"|"prefer"}
func adminAPIHostsPolicy(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	var req struct {
		Policy string `json:"policy"`
	}
	if database == nil || json.NewDecoder(http.MaxBytesReader(w, r.Body, 1024)).Decode(&req) != nil ||
		(req.Policy != "overflow" && req.Policy != "prefer") {
		writeAdminError(w, http.StatusBadRequest, "policy is overflow or prefer")
		return
	}
	if _, err := database.Exec(`INSERT OR REPLACE INTO server_flags(name,value) VALUES(?,?)`, remotehost.PolicyFlag, req.Policy); err != nil {
		writeAdminError(w, http.StatusInternalServerError, err.Error())
		return
	}
	adminAudit(database, r, "match host policy", "", map[string]any{"policy": req.Policy})
	writeAdminJSON(w, map[string]any{"ok": true})
}

// POST /admin/api/hosts/held/{id} {"release": bool}
func adminAPIHostHeld(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	id, err := strconv.ParseInt(mux.Vars(r)["id"], 10, 64)
	var req struct {
		Release *bool `json:"release"`
	}
	if database == nil || err != nil || json.NewDecoder(http.MaxBytesReader(w, r.Body, 1024)).Decode(&req) != nil || req.Release == nil {
		writeAdminError(w, http.StatusBadRequest, "bad request")
		return
	}
	hostID, err := decideHeld(database, id, *req.Release, staffFromRequest(r).label())
	if err != nil {
		writeAdminError(w, http.StatusBadRequest, err.Error())
		return
	}
	action := "match host result rejected"
	if *req.Release {
		action = "match host result released"
	}
	adminAudit(database, r, action, hostID, map[string]any{"held": id})
	writeAdminJSON(w, map[string]any{"ok": true})
}

// adminUndoTime reads "YYYY-MM-DD" or "YYYY-MM-DDTHH:MM" (UTC) as a bound.
func adminUndoTime(v string, end bool) (string, bool) {
	v = strings.Replace(strings.TrimSpace(v), "T", " ", 1)
	if v == "" {
		return "", true
	}
	day, minute := " 00:00:00", ":00"
	if end {
		day, minute = " 23:59:59", ":59"
	}
	switch len(v) {
	case 10:
		v += day
	case 16:
		v += minute
	}
	_, err := time.Parse("2006-01-02 15:04:05", v)
	return v, err == nil
}

// POST /admin/api/hosts/{id}/undo {"from","to","apply"}
func adminAPIHostUndo(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	id := mux.Vars(r)["id"]
	var req struct {
		From  string `json:"from"`
		To    string `json:"to"`
		Apply bool   `json:"apply"`
	}
	if database == nil || json.NewDecoder(http.MaxBytesReader(w, r.Body, 1024)).Decode(&req) != nil {
		writeAdminError(w, http.StatusBadRequest, "bad request")
		return
	}
	from, ok1 := adminUndoTime(req.From, false)
	to, ok2 := adminUndoTime(req.To, true)
	if !ok1 || !ok2 {
		writeAdminError(w, http.StatusBadRequest, "times are YYYY-MM-DD or YYYY-MM-DD HH:MM (UTC)")
		return
	}
	lines, err := undoHostPayouts(database, id, from, to, req.Apply)
	if err != nil {
		writeAdminError(w, http.StatusInternalServerError, err.Error())
		return
	}
	if req.Apply {
		total := int64(0)
		for _, l := range lines {
			total += l.Credits
		}
		adminAudit(database, r, "match host payouts taken back", id, map[string]any{"from": from, "to": to, "players": len(lines), "credits": total})
	}
	writeAdminJSON(w, map[string]any{"players": lines, "applied": req.Apply})
}
