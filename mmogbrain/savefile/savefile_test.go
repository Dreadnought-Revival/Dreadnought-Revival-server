package savefile

import (
	"context"
	"database/sql"
	"encoding/base64"
	"encoding/json"
	"errors"
	"slices"
	"strings"
	"testing"

	mmogdb "github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/db"
)

// Every table and every column of the database is either in a save or named
// here as staying on the server. A new one fails this test until somebody
// decides which.
var staysOnServer = []string{
	"admin_audit", "admin_bans", "admin_chat_mutes", "admin_metrics_samples", "admin_player_notes",
	"chat_messages", "client_crashes", "client_logs", "client_offline_logs", "client_reports", "client_telemetry",
	"fair_play_reviews", "market_price_overrides", "market_sales",
	"match_host_aliases", "match_host_held", "match_host_orders", "match_host_payouts", "match_hosts", "match_members", "match_slots", "matches",
	"player_clock", "player_friends", "player_ignores", "player_queue_prefs", "queue_entries",
	"schema_versions", "server_flags", "staff", "staff_sessions", "techtree_cost_overrides",
	"tune_draft", "tune_versions",
}

var columnsStayOnServer = []string{
	"user_id", "created_at", "updated_at", "last_seen",
	// an autoincrement key shared by all players
	"player_daily_contracts.entry_id",
}

func openDB(t *testing.T) *sql.DB {
	t.Helper()
	database, err := mmogdb.Open(t.TempDir() + "/mmog.db")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = database.Close() })
	return database
}

func queryStrings(t *testing.T, database *sql.DB, query string, args ...any) []string {
	t.Helper()
	rows, err := database.Query(query, args...)
	if err != nil {
		t.Fatal(err)
	}
	defer rows.Close()
	var out []string
	for rows.Next() {
		var s string
		if err := rows.Scan(&s); err != nil {
			t.Fatal(err)
		}
		out = append(out, s)
	}
	return out
}

func TestEveryTableAndColumnIsClassified(t *testing.T) {
	database := openDB(t)
	exported := map[string]Table{}
	for _, table := range Tables {
		if slices.Contains(staysOnServer, table.Name) {
			t.Errorf("%s is both exported and excluded", table.Name)
		}
		exported[table.Name] = table
	}
	all := queryStrings(t, database, `SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%'`)
	for _, name := range all {
		table, ok := exported[name]
		if !ok {
			if !slices.Contains(staysOnServer, name) {
				t.Errorf("table %s is neither in a save nor listed as staying on the server", name)
			}
			continue
		}
		columns := queryStrings(t, database, `SELECT name FROM pragma_table_info(?)`, name)
		if !slices.Contains(columns, "user_id") {
			t.Errorf("%s has no user_id to select one player by", name)
		}
		for _, c := range columns {
			in := slices.Contains(table.Columns, c)
			// battle_results and havoc keep their date: it is their history.
			stays := slices.Contains(columnsStayOnServer, c) || slices.Contains(columnsStayOnServer, name+"."+c)
			if !in && !stays {
				t.Errorf("column %s.%s is not classified", name, c)
			}
		}
		for _, c := range table.Columns {
			if !slices.Contains(columns, c) {
				t.Errorf("%s exports a column it does not have: %s", name, c)
			}
			if c == "user_id" {
				t.Errorf("%s exports user_id", name)
			}
		}
	}
	for name := range exported {
		if !slices.Contains(all, name) {
			t.Errorf("exported table %s does not exist", name)
		}
	}
}

func exec(t *testing.T, database *sql.DB, query string, args ...any) {
	t.Helper()
	if _, err := database.Exec(query, args...); err != nil {
		t.Fatalf("%s: %v", query, err)
	}
}

const (
	alice = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	bob   = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
)

func TestExportHoldsOnlyTheCallersGameData(t *testing.T) {
	database := openDB(t)
	for _, p := range []struct{ id, mark string }{{alice, "ALICE"}, {bob, "BOB"}} {
		exec(t, database, `INSERT INTO player_state(user_id,soft_currency,display_name,last_seen) VALUES(?,?,?,'SEEN-'||?)`, p.id, len(p.mark), p.mark+"-name", p.mark)
		exec(t, database, `INSERT INTO player_ship_loadouts(user_id,loadout_id,native_loadout_id,precast_loadout_id,ship_id,loadout_index,loadout_name,position,active) VALUES(?,1,'n',1,2,0,?,0,1)`, p.id, p.mark+"-ship")
		exec(t, database, `INSERT INTO player_purchases(user_id,item_id,item_type,currency) VALUES(?,7,?,'CR')`, p.id, p.mark+"-item")
		exec(t, database, `INSERT INTO player_save_blobs(user_id,slot,data) VALUES(?,'SGD',?)`, p.id, []byte(p.mark+"\x00blob"))
		exec(t, database, `INSERT INTO battle_results(match_id,user_id,team,outcome) VALUES(?,?,1,'win')`, p.mark+"-match", p.id)
		exec(t, database, `INSERT INTO battle_result_stats(match_id,user_id,stat,value) VALUES(?,?,?,1)`, p.mark+"-match", p.id, p.mark+"-stat")
		// What must stay on the server, under the same player id.
		exec(t, database, `INSERT INTO battle_result_stats(match_id,user_id,stat,value) VALUES(?,?,'check_flag_SECRET',1)`, p.mark+"-match", p.id)
		exec(t, database, `INSERT INTO chat_messages(id,channel,sender_id,content) VALUES(?,'global',?,'SECRET chat')`, p.mark, p.id)
		exec(t, database, `INSERT INTO player_friends(pid_a,pid_b,requester_id,state) VALUES(?,?,?,'SECRET')`, p.id, p.mark, p.id)
		exec(t, database, `INSERT INTO player_ignores(pid,ignored_id) VALUES(?,'SECRET')`, p.id)
		exec(t, database, `INSERT INTO admin_bans(user_id,reason) VALUES(?,'SECRET ban')`, p.id)
		exec(t, database, `INSERT INTO admin_player_notes(user_id,note,actor) VALUES(?,'SECRET note','SECRET actor')`, p.id)
		exec(t, database, `INSERT INTO client_reports(user_id,type,name,desc) VALUES(?,'SECRET','SECRET','SECRET')`, p.id)
		exec(t, database, `INSERT INTO client_telemetry(user_id,rt,battle_id,summary,fields) VALUES(?,'SECRET','SECRET','SECRET','SECRET')`, p.id)
		exec(t, database, `INSERT INTO fair_play_reviews(match_id,user_id,status,note) VALUES('m',?,'SECRET','SECRET')`, p.id)
		exec(t, database, `INSERT INTO player_clock(user_id,utc_offset,pattern,am,pm) VALUES(?,60,'SECRET','S','S')`, p.id)
	}

	save, err := Export(context.Background(), database, alice)
	if err != nil {
		t.Fatal(err)
	}
	raw, err := json.Marshal(save)
	if err != nil {
		t.Fatal(err)
	}
	text := string(raw)
	for _, want := range []string{"ALICE-name", "ALICE-ship", "ALICE-item", "ALICE-match", "ALICE-stat", base64.StdEncoding.EncodeToString([]byte("ALICE\x00blob"))} {
		if !strings.Contains(text, want) {
			t.Errorf("own data missing: %s", want)
		}
	}
	for _, not := range []string{"BOB", base64.StdEncoding.EncodeToString([]byte("BOB\x00blob")), "SECRET", "SEEN-", "check_", alice, bob} {
		if strings.Contains(text, not) {
			t.Errorf("save holds %q", not)
		}
	}
}

func TestExportNeverCreatesAPlayer(t *testing.T) {
	database := openDB(t)
	if _, err := Export(context.Background(), database, alice); !errors.Is(err, ErrNoPlayer) {
		t.Fatalf("err = %v, want ErrNoPlayer", err)
	}
	for _, table := range Tables {
		if n := queryStrings(t, database, `SELECT COUNT(*) FROM `+table.Name); n[0] != "0" {
			t.Errorf("export wrote %s rows into %s", n[0], table.Name)
		}
	}
}
