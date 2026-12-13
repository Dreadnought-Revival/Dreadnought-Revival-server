package main

import (
	"database/sql"
	"encoding/json"
	"fmt"
	"math"
	"net/http"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode/utf8"

	dreadconfig "github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared/dreadgameconfig"
	"github.com/gorilla/mux"
)

// The balancing editor on the admin dashboard (issue #16 step 3): change
// fields of the game's own tune tables, keep them as a draft, publish the
// draft as a numbered tune version, restore an earlier version.
//
// Editable: every table the client's tune manager loads (tuneTableDefs), as
// its backup load reads them -- weapons, projectiles, officers; since
// 2026-12-13 also game modifiers, battle-ready rules and each ability and
// ship-feat table. A value must have the type of the game's value for that
// field.
//
// A published version goes into the tune reply ("1.0.<n>"), which reaches
// only accounts in tune test mode "apply" (or everyone with DN_TUNE_SEND=1).
// Battle servers apply the live version too (battle_tune.go, from the next
// match on), unless switched off on the dashboard.

// tuneTableDef is one editable table: its editor name, the data table a
// battle server exports it as (the mod patches that table's JSON), and how
// the dashboard groups and labels it.
type tuneTableDef struct {
	name, host, group, label string
	rows                     string // the game's rows (JSON array)
}

// The two tune slots the client fills from a folder: AbilitiesTune (every
// table in Abilities/, by asset name) and FeatsTune (ShipFeats/, by name
// without "_OTS_DT"); dreadgameconfig.otsTableSetJSON. Their tables are
// edited one by one as "<slot>.<table>".
const (
	tuneSetAbilities = "AbilitiesTune"
	tuneSetFeats     = "FeatsTune"
)

var tuneTableDefs = sync.OnceValue(func() []tuneTableDef {
	defs := []tuneTableDef{
		{"WeaponsTune", "DN_Weapons_OTS_DT", "Weapons", "Weapons", dreadconfig.WeaponsTuneJSON()},
		{"ProjectilesTune", "DN_Projectile_OTS_DT", "Weapons", "Projectiles", dreadconfig.ProjectilesTuneJSON()},
		{"OfficersTune", "DN_Officers_OTS_DT", "Officers", "Officers (modules)", dreadconfig.OfficersTuneJSON()},
		{"GameModifiersTune", "DN_GameModifiers_DT", "Game rules", "Game modifiers", dreadconfig.GameModifiersTuneJSON()},
		{"BattleReadyTune", "DN_BattleReadyUpdate_DT", "Game rules", "Battle ready", dreadconfig.BattleReadyTuneJSON()},
	}
	for _, set := range []struct {
		slot, group, js string
		host            func(string) string
	}{
		{tuneSetAbilities, "Abilities", dreadconfig.AbilitiesTuneJSON(), func(t string) string { return t }},
		{tuneSetFeats, "Ship feats", dreadconfig.FeatsTuneJSON(), func(t string) string { return t + "_OTS_DT" }},
	} {
		var tables map[string]json.RawMessage
		_ = json.Unmarshal([]byte(set.js), &tables)
		names := make([]string, 0, len(tables))
		for k := range tables {
			names = append(names, k)
		}
		sort.Strings(names)
		for _, k := range names {
			// Abilities/DN_Projectile_OTS_DT is 41 rows of the projectile
			// table under the same name; a battle server patches both
			// copies by that name, so its rows are edited as Projectiles.
			if set.slot == tuneSetAbilities && k == "DN_Projectile_OTS_DT" {
				continue
			}
			defs = append(defs, tuneTableDef{set.slot + "." + k, set.host(k), set.group, k, string(tables[k])})
		}
	}
	return defs
})

func tuneEditableTable(name string) bool {
	_, ok := tuneOriginal()[name]
	return ok
}

// tuneHostTable is the data table a battle server patches for an editor table.
func tuneHostTable(name string) (string, bool) {
	for _, d := range tuneTableDefs() {
		if d.name == name {
			return d.host, true
		}
	}
	return "", false
}

// tuneOriginalRows is a table as the game ships it: row name -> field -> value
// (json.Number, bool, string, or nested).
var tuneOriginal = sync.OnceValue(func() map[string]map[string]map[string]any {
	src := map[string]string{}
	for _, d := range tuneTableDefs() {
		src[d.name] = d.rows
	}
	out := map[string]map[string]map[string]any{}
	for table, js := range src {
		dec := json.NewDecoder(strings.NewReader(js))
		dec.UseNumber()
		var rows []map[string]any
		_ = dec.Decode(&rows)
		m := map[string]map[string]any{}
		for _, r := range rows {
			if n, _ := r["Name"].(string); n != "" {
				m[n] = r
			}
		}
		out[table] = m
	}
	return out
})

// tuneChange is one field's value set in the editor.
type tuneChange struct {
	Table string `json:"table"`
	Row   string `json:"row"`
	Field string `json:"field"`
	Value any    `json:"value"`
}

func tuneChangeKey(table, row, field string) string { return table + "\x00" + row + "\x00" + field }

var tuneEditor struct {
	once      sync.Once
	mu        sync.RWMutex
	published map[string]tuneChange // the live version's changes
	versionID int64                 // 0 = none published
	tables    map[string]string     // tuned table JSON for the live version, by table
}

// loadTuneEditor reads the live version at startup (main) -- the tune reply
// is built inside a request, where a query could deadlock the one
// connection. Lazy for tests.
func loadTuneEditor() {
	tuneEditor.once.Do(func() {
		published := map[string]tuneChange{}
		var id int64
		if database := currentMmogPlayerStateDB(); database != nil {
			var snapshot string
			if database.QueryRow(`SELECT id, changes FROM tune_versions ORDER BY id DESC LIMIT 1`).Scan(&id, &snapshot) == nil {
				for _, c := range decodeTuneChanges(snapshot) {
					published[tuneChangeKey(c.Table, c.Row, c.Field)] = c
				}
			}
		}
		setLiveTuneVersion(id, published)
	})
}

func setLiveTuneVersion(id int64, published map[string]tuneChange) {
	tables := map[string]string{}
	changed := map[string]bool{}
	for _, c := range published {
		changed[c.Table] = true
	}
	for t := range changed {
		if tuneEditableTable(t) {
			tables[t] = tunedTableJSON(t, published)
		}
	}
	tuneEditor.mu.Lock()
	tuneEditor.versionID, tuneEditor.published, tuneEditor.tables = id, published, tables
	tuneEditor.mu.Unlock()
}

// tunedTableJSON is a table with the changes applied, as the reply sends it.
func tunedTableJSON(table string, changes map[string]tuneChange) string {
	orig := tuneOriginal()[table]
	names := make([]string, 0, len(orig))
	for n := range orig {
		names = append(names, n)
	}
	sort.Strings(names)
	rows := make([]map[string]any, 0, len(names))
	for _, n := range names {
		row := make(map[string]any, len(orig[n]))
		for k, v := range orig[n] {
			row[k] = v
		}
		for _, c := range changes {
			if c.Table == table && c.Row == n {
				row[c.Field] = c.Value
			}
		}
		rows = append(rows, row)
	}
	b, err := json.Marshal(rows)
	if err != nil {
		return "[]"
	}
	return string(b)
}

// liveTuneTableJSON is what the reply sends for a table: the live version's
// table, or the game's own.
func liveTuneTableJSON(name, original string) string {
	if !tuneEditableTable(name) {
		return original
	}
	loadTuneEditor()
	tuneEditor.mu.RLock()
	defer tuneEditor.mu.RUnlock()
	if tuneEditor.versionID == 0 || len(tuneEditor.published) == 0 {
		return original
	}
	if js, ok := tuneEditor.tables[name]; ok {
		return js
	}
	return original
}

// liveTuneSetJSON is what the reply sends for AbilitiesTune or FeatsTune (a
// JSON object of tables): each table with live changes replaced by its tuned
// rows, the rest as the game has them. The abilities' copy of
// DN_Projectile_OTS_DT gets the ProjectilesTune changes, as a battle server
// does.
func liveTuneSetJSON(slot, original string) string {
	loadTuneEditor()
	tuneEditor.mu.RLock()
	defer tuneEditor.mu.RUnlock()
	if tuneEditor.versionID == 0 || len(tuneEditor.published) == 0 {
		return original
	}
	var tables map[string]json.RawMessage
	if json.Unmarshal([]byte(original), &tables) != nil {
		return original
	}
	replaced := false
	for k := range tables {
		if js, ok := tuneEditor.tables[slot+"."+k]; ok {
			tables[k], replaced = json.RawMessage(js), true
		}
	}
	if slot == tuneSetAbilities {
		if raw, ok := tables["DN_Projectile_OTS_DT"]; ok {
			if js := tuneTableWithChanges(string(raw), "ProjectilesTune", tuneEditor.published); js != "" {
				tables["DN_Projectile_OTS_DT"], replaced = json.RawMessage(js), true
			}
		}
	}
	if !replaced {
		return original
	}
	b, err := json.Marshal(tables)
	if err != nil {
		return original
	}
	return string(b)
}

// tuneTableWithChanges applies an editor table's changes to rows of the same
// names in another copy of that table; "" if none of them is there.
func tuneTableWithChanges(rowsJSON, table string, changes map[string]tuneChange) string {
	dec := json.NewDecoder(strings.NewReader(rowsJSON))
	dec.UseNumber()
	var rows []map[string]any
	if dec.Decode(&rows) != nil {
		return ""
	}
	n := 0
	for _, row := range rows {
		name, _ := row["Name"].(string)
		for _, c := range changes {
			if c.Table == table && c.Row == name {
				row[c.Field] = c.Value
				n++
			}
		}
	}
	if n == 0 {
		return ""
	}
	b, err := json.Marshal(rows)
	if err != nil {
		return ""
	}
	return string(b)
}

// liveTuneVersion is the version the reply carries in apply mode.
func liveTuneVersion() string {
	loadTuneEditor()
	tuneEditor.mu.RLock()
	defer tuneEditor.mu.RUnlock()
	return "1.0." + strconv.FormatInt(tuneEditor.versionID, 10)
}

func decodeTuneChanges(s string) []tuneChange {
	dec := json.NewDecoder(strings.NewReader(s))
	dec.UseNumber()
	var out []tuneChange
	_ = dec.Decode(&out)
	return out
}

// tuneWholeNumberField reports whether a game value is an integer field: a
// number written without a decimal point in the cooked table ("1000", not
// "1000.0"). The page gets it as "whole", because a browser reads both as 1000.
func tuneWholeNumberField(orig any) bool {
	return tuneValueKind(orig) == "number" && !strings.ContainsAny(fmt.Sprint(orig), ".eE")
}

// tuneMaxTextLen is the longest text value the editor accepts.
const tuneMaxTextLen = 2000

// tuneValueKind is a value's type for validation: number, bool, string or other.
func tuneValueKind(v any) string {
	switch v.(type) {
	case json.Number, float64:
		return "number"
	case bool:
		return "bool"
	case string:
		return "string"
	}
	return "other"
}

// checkTuneChange validates one change against the game's row.
func checkTuneChange(c tuneChange) string {
	if !tuneEditableTable(c.Table) {
		return c.Table + " is not an editable table"
	}
	row, ok := tuneOriginal()[c.Table][c.Row]
	if !ok {
		return c.Table + " has no row " + c.Row
	}
	orig, ok := row[c.Field]
	if !ok || c.Field == "Name" {
		return c.Row + " has no field " + c.Field
	}
	kind := tuneValueKind(orig)
	if kind == "other" {
		return c.Field + " is not a plain value and cannot be edited here"
	}
	if tuneValueKind(c.Value) != kind {
		return fmt.Sprintf("%s.%s is a %s", c.Row, c.Field, kind)
	}
	if kind == "number" {
		f, err := strconv.ParseFloat(fmt.Sprint(c.Value), 64)
		if err != nil || math.IsNaN(f) || math.IsInf(f, 0) || math.Abs(f) > 1e9 {
			return c.Row + "." + c.Field + ": not a usable number"
		}
		// A whole number in the game's table is read with the int accessor
		// (0x238000), which would cut 1.5 to 1.
		if tuneWholeNumberField(orig) && f != math.Trunc(f) {
			return c.Row + "." + c.Field + " is a whole number"
		}
	}
	// Officer effects are scripts as text, up to 1,314 characters in the game
	// (SURVIVALINSTINCT.m_effects); the limit was 200, which locked four of
	// them. The battle-server mod takes values up to tuneMaxTextLen too.
	if kind == "string" && utf8.RuneCountInString(c.Value.(string)) > tuneMaxTextLen {
		return c.Row + "." + c.Field + ": too long"
	}
	// The battle servers get the values as tab-separated lines and write
	// them into JSON text (battle_tune.go).
	if kind == "string" && strings.ContainsAny(c.Value.(string), "\t\n\r\"\\") {
		return c.Row + "." + c.Field + ": no tabs, line breaks, quotes or backslashes"
	}
	return ""
}

// --- draft storage ------------------------------------------------------------------

func loadTuneDraft(database *sql.DB) (map[string]tuneChange, error) {
	out := map[string]tuneChange{}
	rows, err := database.Query(`SELECT table_name, row_name, field, value FROM tune_draft`)
	if err != nil {
		return nil, err
	}
	var all []tuneChange
	for rows.Next() {
		var c tuneChange
		var v string
		if rows.Scan(&c.Table, &c.Row, &c.Field, &v) == nil {
			dec := json.NewDecoder(strings.NewReader(v))
			dec.UseNumber()
			_ = dec.Decode(&c.Value)
			all = append(all, c)
		}
	}
	_ = rows.Close()
	for _, c := range all {
		out[tuneChangeKey(c.Table, c.Row, c.Field)] = c
	}
	return out, nil
}

func sortedTuneChanges(m map[string]tuneChange) []tuneChange {
	out := make([]tuneChange, 0, len(m))
	for _, c := range m {
		out = append(out, c)
	}
	sort.Slice(out, func(i, j int) bool {
		return tuneChangeKey(out[i].Table, out[i].Row, out[i].Field) < tuneChangeKey(out[j].Table, out[j].Row, out[j].Field)
	})
	return out
}

func sameTuneValue(a, b any) bool { return fmt.Sprint(a) == fmt.Sprint(b) }

// --- admin API ---------------------------------------------------------------------

func registerAdminTuneEditor(api *mux.Router) {
	api.HandleFunc("/tune", adminAPITune).Methods(http.MethodGet)
	api.HandleFunc("/tune/table/{table}", adminAPITuneTable).Methods(http.MethodGet)
	api.HandleFunc("/tune/draft", adminAPITuneDraft).Methods(http.MethodPost)
	api.HandleFunc("/tune/publish", adminAPITunePublish).Methods(http.MethodPost)
	api.HandleFunc("/tune/discard", adminAPITuneDiscard).Methods(http.MethodPost)
	api.HandleFunc("/tune/restore", adminAPITuneRestore).Methods(http.MethodPost)
	api.HandleFunc("/tune/battle", adminAPITuneBattleServers).Methods(http.MethodPost)
	api.HandleFunc("/tune/apply-slots", adminAPITuneApplySlots).Methods(http.MethodPost)
	api.HandleFunc("/tune/battle", adminAPITuneBattleStatus).Methods(http.MethodGet)
	api.HandleFunc("/tune/versions/{id}", adminAPITuneVersion).Methods(http.MethodGet)
}

type tuneDiffRow struct {
	Table     string `json:"table"`
	Row       string `json:"row"`
	Field     string `json:"field"`
	Original  any    `json:"original"`
	Published any    `json:"published"` // nil = the game's value
	Draft     any    `json:"draft"`     // nil = the game's value
}

func adminTuneJSON(database *sql.DB) (map[string]any, error) {
	loadTuneEditor()
	draft, err := loadTuneDraft(database)
	if err != nil {
		return nil, err
	}
	tuneEditor.mu.RLock()
	published := tuneEditor.published
	versionID := tuneEditor.versionID
	tuneEditor.mu.RUnlock()

	keys := map[string]bool{}
	for k := range draft {
		keys[k] = true
	}
	for k := range published {
		keys[k] = true
	}
	diff := []tuneDiffRow{}
	pending := 0
	for k := range keys {
		var c tuneChange
		if d, ok := draft[k]; ok {
			c = d
		} else {
			c = published[k]
		}
		d := tuneDiffRow{Table: c.Table, Row: c.Row, Field: c.Field, Original: tuneOriginal()[c.Table][c.Row][c.Field]}
		if p, ok := published[k]; ok {
			d.Published = p.Value
		}
		if dv, ok := draft[k]; ok {
			d.Draft = dv.Value
		}
		if !sameTuneValue(d.Published, d.Draft) {
			pending++
		}
		diff = append(diff, d)
	}
	sort.Slice(diff, func(i, j int) bool {
		return tuneChangeKey(diff[i].Table, diff[i].Row, diff[i].Field) < tuneChangeKey(diff[j].Table, diff[j].Row, diff[j].Field)
	})

	versions := []map[string]any{}
	if rows, err := database.Query(`SELECT id, created_at, actor, note, changes FROM tune_versions ORDER BY id DESC LIMIT 20`); err == nil {
		for rows.Next() {
			var id int64
			var at, actor, note, changes string
			if rows.Scan(&id, &at, &actor, &note, &changes) == nil {
				versions = append(versions, map[string]any{"id": id, "version": "1.0." + strconv.FormatInt(id, 10),
					"at": at, "actor": actor, "note": note, "changes": len(decodeTuneChanges(changes)), "live": id == versionID})
			}
		}
		_ = rows.Close()
	}
	tables := []map[string]any{}
	for _, d := range tuneTableDefs() {
		tables = append(tables, map[string]any{"name": d.name, "rows": len(tuneOriginal()[d.name]), "editable": true,
			"group": d.group, "label": d.label})
	}
	loadTuneTestAccounts()
	tuneTestAccounts.mu.RLock()
	accounts := []map[string]any{}
	for pid, mode := range tuneTestAccounts.mode {
		accounts = append(accounts, map[string]any{"pid": pid, "mode": mode})
	}
	tuneTestAccounts.mu.RUnlock()
	sort.Slice(accounts, func(i, j int) bool { return accounts[i]["pid"].(string) < accounts[j]["pid"].(string) })
	for _, a := range accounts {
		a["name"] = adminPlayerName(a["pid"].(string))
	}
	live := "none (the game's own values)"
	if versionID > 0 {
		live = "1.0." + strconv.FormatInt(versionID, 10)
	}
	return map[string]any{"live": live, "live_id": versionID, "pending": pending, "diff": diff, "versions": versions,
		"tables": tables, "test_accounts": accounts, "everyone": tuneSendToEveryone(),
		"battle_servers": tuneOnBattleServers(), "battle_server_tables": tuneHostTableNames(),
		"apply_slots": tuneApplySlotsSent(), "apply_slot_names": tuneApplySlotNames}, nil
}

func tuneSendToEveryone() bool { return strings.TrimSpace(getenv("DN_TUNE_SEND", "")) == "1" }

func adminAPITune(w http.ResponseWriter, _ *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	out, err := adminTuneJSON(database)
	if err != nil {
		writeAdminError(w, http.StatusInternalServerError, err.Error())
		return
	}
	writeAdminJSON(w, out)
}

// adminAPITuneTable lists rows of a table matching q (by row name), up to
// 30, with every field's game, published and draft value.
func adminAPITuneTable(w http.ResponseWriter, r *http.Request) {
	table := mux.Vars(r)["table"]
	orig, ok := tuneOriginal()[table]
	if !ok {
		writeAdminError(w, http.StatusNotFound, "no editable table "+table)
		return
	}
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	draft, err := loadTuneDraft(database)
	if err != nil {
		writeAdminError(w, http.StatusInternalServerError, err.Error())
		return
	}
	loadTuneEditor()
	tuneEditor.mu.RLock()
	published := tuneEditor.published
	tuneEditor.mu.RUnlock()
	q := strings.ToLower(strings.TrimSpace(r.URL.Query().Get("q")))
	exact := r.URL.Query().Get("exact") // one row by its full name (the row editor)
	names := []string{}
	for n := range orig {
		if exact != "" {
			if n == exact {
				names = append(names, n)
			}
		} else if q == "" || strings.Contains(strings.ToLower(n), q) {
			names = append(names, n)
		}
	}
	sort.Strings(names)
	total := len(names)
	// limit: 30 rows by default (the row editor); the table browser asks for
	// up to 500 names (names=1: name + number of fields set, no field list).
	limit := 30
	if v, err := strconv.Atoi(r.URL.Query().Get("limit")); err == nil && v >= 1 && v <= 500 {
		limit = v
	}
	if len(names) > limit {
		names = names[:limit]
	}
	if r.URL.Query().Get("names") == "1" {
		type brief struct {
			Name    string `json:"name"`
			Fields  int    `json:"fields"`
			Draft   int    `json:"draft"`   // fields with a draft value
			Changed int    `json:"changed"` // fields with a published value
		}
		out := []brief{}
		for _, n := range names {
			b := brief{Name: n, Fields: len(orig[n]) - 1}
			for k := range orig[n] {
				if _, ok := draft[tuneChangeKey(table, n, k)]; ok {
					b.Draft++
				}
				if _, ok := published[tuneChangeKey(table, n, k)]; ok {
					b.Changed++
				}
			}
			out = append(out, b)
		}
		writeAdminJSON(w, map[string]any{"table": table, "editable": tuneEditableTable(table), "total": total, "names": out})
		return
	}
	type field struct {
		Field     string `json:"field"`
		Kind      string `json:"kind"`
		Whole     bool   `json:"whole,omitempty"` // an integer field: no decimals
		Original  any    `json:"original"`
		Published any    `json:"published"`
		Draft     any    `json:"draft"`
	}
	type row struct {
		Name   string  `json:"name"`
		Fields []field `json:"fields"`
	}
	rows := []row{}
	for _, n := range names {
		keys := make([]string, 0, len(orig[n]))
		for k := range orig[n] {
			if k != "Name" {
				keys = append(keys, k)
			}
		}
		sort.Strings(keys)
		x := row{Name: n}
		for _, k := range keys {
			f := field{Field: k, Kind: tuneValueKind(orig[n][k]), Whole: tuneWholeNumberField(orig[n][k]), Original: orig[n][k]}
			if p, ok := published[tuneChangeKey(table, n, k)]; ok {
				f.Published = p.Value
			}
			if d, ok := draft[tuneChangeKey(table, n, k)]; ok {
				f.Draft = d.Value
			}
			x.Fields = append(x.Fields, f)
		}
		rows = append(rows, x)
	}
	writeAdminJSON(w, map[string]any{"table": table, "editable": tuneEditableTable(table), "total": total, "rows": rows})
}

// adminAPITuneDraft sets draft values: {changes: [{table,row,field,value}]};
// a value of null removes the field from the draft (back to the game's).
func adminAPITuneDraft(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	var req struct {
		Changes []tuneChange `json:"changes"`
	}
	dec := json.NewDecoder(http.MaxBytesReader(w, r.Body, 1<<20))
	dec.UseNumber()
	if err := dec.Decode(&req); err != nil || len(req.Changes) == 0 || len(req.Changes) > 2000 {
		writeAdminError(w, http.StatusBadRequest, "send 1 to 2000 changes")
		return
	}
	for _, c := range req.Changes {
		if c.Value == nil {
			if !tuneEditableTable(c.Table) {
				writeAdminError(w, http.StatusBadRequest, c.Table+" cannot be edited")
				return
			}
			continue
		}
		if why := checkTuneChange(c); why != "" {
			writeAdminError(w, http.StatusBadRequest, why)
			return
		}
	}
	tx, err := database.Begin()
	if err != nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	defer func() { _ = tx.Rollback() }()
	for _, c := range req.Changes {
		if c.Value == nil || sameTuneValue(c.Value, tuneOriginal()[c.Table][c.Row][c.Field]) {
			_, err = tx.Exec(`DELETE FROM tune_draft WHERE table_name=? AND row_name=? AND field=?`, c.Table, c.Row, c.Field)
		} else {
			v, _ := json.Marshal(c.Value)
			_, err = tx.Exec(`INSERT INTO tune_draft(table_name,row_name,field,value) VALUES(?,?,?,?)
				ON CONFLICT(table_name,row_name,field) DO UPDATE SET value=excluded.value, updated_at=datetime('now')`,
				c.Table, c.Row, c.Field, string(v))
		}
		if err != nil {
			writeAdminError(w, http.StatusInternalServerError, "could not save the draft")
			return
		}
	}
	if err := tx.Commit(); err != nil {
		writeAdminError(w, http.StatusInternalServerError, "could not save the draft")
		return
	}
	adminAudit(database, r, "tune draft edit", "", map[string]any{"fields": len(req.Changes)})
	adminAPITune(w, r)
}

// adminAPITunePublish makes the draft the live tune version.
func adminAPITunePublish(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	var req struct {
		Note string `json:"note"`
	}
	_ = json.NewDecoder(http.MaxBytesReader(w, r.Body, 4096)).Decode(&req)
	req.Note = strings.TrimSpace(req.Note)
	if utf8.RuneCountInString(req.Note) > 300 {
		writeAdminError(w, http.StatusBadRequest, "the note is 300 characters at most")
		return
	}
	draft, err := loadTuneDraft(database)
	if err != nil {
		writeAdminError(w, http.StatusInternalServerError, err.Error())
		return
	}
	loadTuneEditor()
	tuneEditor.mu.RLock()
	published := tuneEditor.published
	tuneEditor.mu.RUnlock()
	if len(draft) == len(published) {
		same := true
		for k, d := range draft {
			if p, ok := published[k]; !ok || !sameTuneValue(p.Value, d.Value) {
				same = false
				break
			}
		}
		if same {
			writeAdminError(w, http.StatusConflict, "the draft is the same as the live version")
			return
		}
	}
	for _, c := range draft {
		if why := checkTuneChange(c); why != "" {
			writeAdminError(w, http.StatusBadRequest, "the draft has an invalid value: "+why)
			return
		}
	}
	changes := sortedTuneChanges(draft)
	snapshot, _ := json.Marshal(changes)
	actor := r.RemoteAddr
	if i := strings.LastIndex(actor, ":"); i > 0 {
		actor = strings.Trim(actor[:i], "[]")
	}
	res, err := database.Exec(`INSERT INTO tune_versions(actor, note, changes) VALUES(?,?,?)`, actor, req.Note, string(snapshot))
	if err != nil {
		writeAdminError(w, http.StatusInternalServerError, "could not publish")
		return
	}
	id, _ := res.LastInsertId()
	setLiveTuneVersion(id, draft)
	adminAudit(database, r, "tune publish", "", map[string]any{"version": "1.0." + strconv.FormatInt(id, 10),
		"changes": len(changes), "note": req.Note})
	adminAPITune(w, r)
}

// adminAPITuneDiscard puts the draft back to the live version.
func adminAPITuneDiscard(w http.ResponseWriter, r *http.Request) {
	loadTuneEditor()
	tuneEditor.mu.RLock()
	published := tuneEditor.published
	tuneEditor.mu.RUnlock()
	if !replaceTuneDraft(w, published) {
		return
	}
	adminAudit(currentMmogPlayerStateDB(), r, "tune draft discarded", "", nil)
	adminAPITune(w, r)
}

// adminAPITuneRestore puts an earlier version (or, with id 0, the game's own
// values) into the draft; publishing it makes it live again.
func adminAPITuneRestore(w http.ResponseWriter, r *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	var req struct {
		ID int64 `json:"id"`
	}
	if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, 1024)).Decode(&req); err != nil || req.ID < 0 {
		writeAdminError(w, http.StatusBadRequest, "send the version id (0 = the game's own values)")
		return
	}
	changes := map[string]tuneChange{}
	if req.ID > 0 {
		var snapshot string
		if err := database.QueryRow(`SELECT changes FROM tune_versions WHERE id=?`, req.ID).Scan(&snapshot); err != nil {
			writeAdminError(w, http.StatusNotFound, "no such version")
			return
		}
		for _, c := range decodeTuneChanges(snapshot) {
			changes[tuneChangeKey(c.Table, c.Row, c.Field)] = c
		}
	}
	if !replaceTuneDraft(w, changes) {
		return
	}
	adminAudit(database, r, "tune draft restored", "", map[string]any{"from_version": req.ID})
	adminAPITune(w, r)
}

func replaceTuneDraft(w http.ResponseWriter, changes map[string]tuneChange) bool {
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return false
	}
	tx, err := database.Begin()
	if err != nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return false
	}
	defer func() { _ = tx.Rollback() }()
	if _, err := tx.Exec(`DELETE FROM tune_draft`); err != nil {
		writeAdminError(w, http.StatusInternalServerError, "could not reset the draft")
		return false
	}
	for _, c := range changes {
		v, _ := json.Marshal(c.Value)
		if _, err := tx.Exec(`INSERT INTO tune_draft(table_name,row_name,field,value) VALUES(?,?,?,?)`, c.Table, c.Row, c.Field, string(v)); err != nil {
			writeAdminError(w, http.StatusInternalServerError, "could not reset the draft")
			return false
		}
	}
	if err := tx.Commit(); err != nil {
		writeAdminError(w, http.StatusInternalServerError, "could not reset the draft")
		return false
	}
	return true
}

// adminAPITuneVersion is one published version's changes next to the game's
// own values (the preview before a restore). Read-only.
func adminAPITuneVersion(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseInt(mux.Vars(r)["id"], 10, 64)
	database := currentMmogPlayerStateDB()
	if err != nil || id < 1 {
		writeAdminError(w, http.StatusBadRequest, "send a version id")
		return
	}
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	var at, actor, note, snapshot string
	if database.QueryRow(`SELECT created_at, actor, note, changes FROM tune_versions WHERE id=?`, id).Scan(&at, &actor, &note, &snapshot) != nil {
		writeAdminError(w, http.StatusNotFound, "no such version")
		return
	}
	changes := []tuneDiffRow{}
	for _, c := range sortedTuneChanges(tuneChangesMap(decodeTuneChanges(snapshot))) {
		changes = append(changes, tuneDiffRow{Table: c.Table, Row: c.Row, Field: c.Field,
			Original: tuneOriginal()[c.Table][c.Row][c.Field], Published: c.Value, Draft: c.Value})
	}
	writeAdminJSON(w, map[string]any{"id": id, "version": "1.0." + strconv.FormatInt(id, 10), "at": at, "actor": actor, "note": note, "changes": changes})
}

func tuneChangesMap(list []tuneChange) map[string]tuneChange {
	m := map[string]tuneChange{}
	for _, c := range list {
		m[tuneChangeKey(c.Table, c.Row, c.Field)] = c
	}
	return m
}

// adminAPITuneBattleStatus: what the battle servers apply and which running
// hosts started before the live version was published. A host reads
// /battle/tune once, at map load (battle_tune.go), and the server keeps no
// record of what each host was given, so "older" is DERIVED from the start
// time (GUESS: assumes the host's map load is at its start time), not read
// from the host. The control plane being unreachable is reported, not an error.
func adminAPITuneBattleStatus(w http.ResponseWriter, _ *http.Request) {
	database := currentMmogPlayerStateDB()
	if database == nil {
		writeAdminError(w, http.StatusServiceUnavailable, "database unavailable")
		return
	}
	loadTuneEditor()
	tuneEditor.mu.RLock()
	id := tuneEditor.versionID
	tuneEditor.mu.RUnlock()
	on := tuneOnBattleServers()
	var publishedAt string
	if id > 0 {
		_ = database.QueryRow(`SELECT created_at FROM tune_versions WHERE id=?`, id).Scan(&publishedAt)
	}
	type host struct {
		Port    int    `json:"port"`
		Mode    string `json:"mode"`
		Map     string `json:"map"`
		Started string `json:"started_at"`
		Version string `json:"version"` // what the host most likely applies
		Basis   string `json:"basis"`
	}
	hosts := []host{}
	errText := ""
	instances, err := controlPlaneInstances()
	if err != nil {
		errText = "the control plane does not answer: " + err.Error()
	}
	pub := tuneParseTime(publishedAt)
	for _, in := range instances {
		if !in.Running {
			continue
		}
		h := host{Port: in.Port, Mode: in.GameMode, Map: in.Map, Started: in.StartedAt}
		started := tuneParseTime(in.StartedAt)
		switch {
		case !on || id == 0:
			h.Version, h.Basis = "game's own values", "battle servers apply nothing now"
		case started.IsZero() || pub.IsZero():
			h.Version, h.Basis = "unknown", "start or publish time unreadable"
		case started.Before(pub):
			h.Version, h.Basis = "older than live", "started before the live version was published"
		default:
			h.Version, h.Basis = "1.0."+strconv.FormatInt(id, 10), "started after the live version was published"
		}
		hosts = append(hosts, h)
	}
	writeAdminJSON(w, map[string]any{"on": on, "live": id, "published_at": publishedAt, "tables": tuneHostTableNames(),
		"hosts": hosts, "error": errText})
}

// tuneParseTime reads RFC 3339 or SQLite "YYYY-MM-DD HH:MM:SS" (UTC); zero if unreadable.
func tuneParseTime(s string) time.Time {
	for _, layout := range []string{time.RFC3339Nano, "2006-01-02 15:04:05"} {
		if t, err := time.ParseInLocation(layout, s, time.UTC); err == nil {
			return t
		}
	}
	return time.Time{}
}
