package main

import (
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"io"
	"net/http"
	"strings"
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// mmogNode is a decoded field of the binary document (test-only reader).
type mmogNode struct {
	name     string
	tag      byte
	str      string
	children []*mmogNode
}

func (n *mmogNode) child(name string) *mmogNode {
	for _, c := range n.children {
		if strings.EqualFold(c.name, name) { // the client compares names case-insensitively
			return c
		}
	}
	return nil
}

// decodeMmogNodes reads fields until the end of b or a container end marker.
func decodeMmogNodes(t *testing.T, b []byte, i int) ([]*mmogNode, int) {
	t.Helper()
	var out []*mmogNode
	for i+1 < len(b) {
		if b[i] == 0 && b[i+1] == 0x0e { // container end (or the root's)
			return out, i + 6
		}
		nameLen := int(b[i])
		n := &mmogNode{name: string(b[i+1 : i+1+nameLen]), tag: b[i+1+nameLen]}
		i += 2 + nameLen
		switch n.tag {
		case 0x0c, 0x0d:
			i += 4
			n.children, i = decodeMmogNodes(t, b, i)
		case 0x09, 0x0a:
			l := int(binary.LittleEndian.Uint32(b[i:]))
			n.str = string(b[i+4 : i+4+l])
			i += 4 + l
		case 0x05:
			i++
		case 0x56, 0x57:
			i += 4
		default:
			t.Fatalf("unknown tag 0x%02x for %q at %d", n.tag, n.name, i)
		}
		out = append(out, n)
	}
	return out, i
}

func tuneDocumentOf(t *testing.T, payload []byte) *mmogNode {
	t.Helper()
	if rt := protocol.ExtractStringField(payload, "RT"); rt != "YA_TuneReturn" {
		t.Fatalf("RT = %q, want YA_TuneReturn", rt)
	}
	blob, ok := protocol.ExtractBytesField(payload, "packed")
	if !ok {
		t.Fatal("no packed field")
	}
	r, err := zlib.NewReader(bytes.NewReader(blob))
	if err != nil {
		t.Fatal(err)
	}
	doc, err := io.ReadAll(r)
	if err != nil {
		t.Fatal(err)
	}
	nodes, end := decodeMmogNodes(t, doc, 0)
	if end != len(doc) {
		t.Fatalf("document decoded to %d of %d bytes", end, len(doc))
	}
	// Walk it as the client does: the inflate task hands Set() the root's
	// FIRST CHILD (0x142A4C64E: mov rdx,[rsp+0x58] = node+0x18), and Set()
	// looks "Returning" up in that. Looking it up at the root, as this helper
	// did, passed while every client read an empty version (2026-12-11).
	if len(nodes) == 0 {
		t.Fatal("empty document")
	}
	ret := nodes[0].child("Returning")
	if ret == nil {
		t.Fatalf("no Returning inside the root's first child %q (Set() looks nowhere else)", nodes[0].name)
	}
	return ret
}

// The reply as YTuneManager::Set and its rebuild read it: Returning ->
// MetaData -> Version, and each table an ARRAY of row objects keyed by
// "Name", scalars as strings, bools "True"/"False".
func TestTuneReplyIsWhatTheClientWalks(t *testing.T) {
	t.Setenv("DN_TUNE_SEND", "1")
	ret := tuneDocumentOf(t, buildMmogTunePayload())
	if md := ret.child("MetaData"); md == nil || md.child("Version") == nil || md.child("Version").str != tuneApplyVersion {
		t.Fatalf("MetaData.Version missing or not %s", tuneApplyVersion)
	}
	// The shapes the client's own backup load (0x3C83D0) gives each slot:
	// one table as an array of rows, or (abilities, feats) an object of
	// tables named after them. HavocTune is not filled there and not sent.
	for _, table := range []string{"WeaponsTune", "BattleReadyTune", "ProjectilesTune",
		"OfficersTune", "GameModifiersTune"} {
		n := ret.child(table)
		if n == nil || n.tag != 0x0d || len(n.children) == 0 {
			t.Fatalf("%s is not a filled array (the rebuild walks its children)", table)
		}
	}
	if ret.child("HavocTune") != nil {
		t.Error("HavocTune sent; the client's backup load leaves that slot empty")
	}
	for table, want := range map[string]struct {
		count       int
		child, row  string
		field, text string
	}{
		"AbilitiesTune": {24, "DN_AbilityPulse_OTS_DT", "AB_AS_Per_Pls_EnDec_BP", "m_contextActionType", "YCAT_None"},
		"FeatsTune":     {75, "DN_Feats_AssaultHeavy", "EnergyOnThrust", "m_enabling", "OnAcquire()"},
	} {
		n := ret.child(table)
		if n == nil || n.tag != 0x0c || len(n.children) != want.count {
			t.Fatalf("%s is not an object of %d tables", table, want.count)
		}
		sub := n.child(want.child)
		if sub == nil || sub.tag != 0x0d {
			t.Fatalf("%s has no table %s", table, want.child)
		}
		found := false
		for _, row := range sub.children {
			if r := row.child("Name"); r != nil && r.str == want.row {
				found = true
				// As the game's export writes it (logged on a battle server
				// 2026-12-11): enums without their type prefix.
				if f := row.child(want.field); f == nil || f.str != want.text {
					t.Errorf("%s/%s/%s.%s = %+v, want %q", table, want.child, want.row, want.field, f, want.text)
				}
			}
		}
		if !found {
			t.Errorf("%s/%s has no row %s", table, want.child, want.row)
		}
	}
	// Fixed-size lists as the export writes them: "m_cooldownWin": [0, -1, 0.1, 0].
	for _, row := range ret.child("BattleReadyTune").children {
		if l := row.child("m_cooldownWin"); l == nil || l.tag != 0x0d || len(l.children) != 4 {
			t.Errorf("BattleReadyTune row %v: m_cooldownWin is not a list of 4", row.child("Name"))
		}
	}
	rows := func(table string) map[string]*mmogNode {
		out := map[string]*mmogNode{}
		for _, row := range ret.child(table).children {
			if row.tag != 0x0c || row.name != "" {
				t.Fatalf("%s row is not an unnamed object", table)
			}
			name := row.child("Name")
			if name == nil || name.str == "" {
				t.Fatalf("%s row without Name", table)
			}
			out[name.str] = row
		}
		return out
	}
	weapons := rows("WeaponsTune")
	for _, want := range clientRequestedWeaponRows {
		row := weapons[want]
		if row == nil {
			t.Errorf("WeaponsTune has no row %q", want)
			continue
		}
		if dmg := row.child("m_damageHigh"); dmg == nil || dmg.tag != 0x09 || dmg.str == "" {
			t.Errorf("%s m_damageHigh is not a numeric string: %+v", want, dmg)
		}
		if b := row.child("m_ignoreShields"); b == nil || (b.str != "True" && b.str != "False") {
			t.Errorf("%s m_ignoreShields is not True/False: %+v", want, b)
		}
	}
	projectiles := rows("ProjectilesTune")
	if len(projectiles) < 300 {
		t.Errorf("ProjectilesTune has %d rows, want the cooked table's 393", len(projectiles))
	}
	for name, row := range projectiles {
		if len(row.children) < 10 {
			t.Errorf("projectile %s carries only %d fields (the old builder sent names only)", name, len(row.children))
		}
		break
	}
	if len(rows("OfficersTune")) == 0 {
		t.Error("OfficersTune has no rows")
	}
	t.Logf("weapons %d, projectiles %d, compressed %d bytes", len(weapons), len(projectiles),
		len(compressMmogDocument(buildMmogTuneDocument())))
}

// Only test accounts get the real reply; "check" carries the client's own
// version so Set changes nothing.
func TestTuneReplyPerTestAccount(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	t.Setenv("DN_TUNE_SEND", "")
	loadTuneTestAccounts()
	tuneTestAccounts.mu.Lock()
	tuneTestAccounts.mode = map[string]string{}
	tuneTestAccounts.mu.Unlock()
	if err := seedMmogPlayerState(database, adminTestPID); err != nil {
		t.Fatal(err)
	}
	if rt := protocol.ExtractStringField(buildMmogTuneReplyFor(adminTestPID, nil), "RT"); rt != "YA_Tune" {
		t.Fatalf("an ordinary account got RT %q; it must get the dropped reply", rt)
	}
	r := adminTestRouter()
	if rec := adminPost(r, "/admin/api/players/"+adminTestPID+"/tune-test", "test-admin-key", `{"mode":"sometimes"}`); rec.Code != http.StatusBadRequest {
		t.Errorf("bad mode: %d", rec.Code)
	}
	if rec := adminPost(r, "/admin/api/players/"+adminTestPID+"/tune-test", "test-admin-key", `{"mode":"check"}`); rec.Code != http.StatusOK {
		t.Fatalf("set check: %d %s", rec.Code, rec.Body.String())
	}
	if v := tuneDocumentOf(t, buildMmogTuneReplyFor(adminTestPID, nil)).child("MetaData").child("Version").str; v != tuneCheckVersion {
		t.Errorf("check reply version %q, want %q", v, tuneCheckVersion)
	}
	if rec := adminPost(r, "/admin/api/players/"+adminTestPID+"/tune-test", "test-admin-key", `{"mode":"apply"}`); rec.Code != http.StatusOK {
		t.Fatalf("set apply: %d", rec.Code)
	}
	if v := tuneDocumentOf(t, buildMmogTuneReplyFor(adminTestPID, nil)).child("MetaData").child("Version").str; v != tuneApplyVersion {
		t.Errorf("apply reply version %q, want %q", v, tuneApplyVersion)
	}
	if rec := adminPost(r, "/admin/api/players/"+adminTestPID+"/tune-test", "test-admin-key", `{"mode":""}`); rec.Code != http.StatusOK {
		t.Fatalf("set off: %d", rec.Code)
	}
	if rt := protocol.ExtractStringField(buildMmogTuneReplyFor(adminTestPID, nil), "RT"); rt != "YA_Tune" {
		t.Errorf("after off the account got RT %q", rt)
	}
	var audits int
	_ = database.QueryRow(`SELECT COUNT(*) FROM admin_audit WHERE action='tune test'`).Scan(&audits)
	if audits != 3 {
		t.Errorf("%d audit rows, want 3", audits)
	}
}

// tuneRequest is YA_Tune as the client sends it.
func tuneRequest(version string) []byte {
	b := protocol.AppendStringField(nil, "RT", "YA_Tune")
	b = protocol.AppendStringField(b, "requestVersion", version)
	b, _ = protocol.AppendObjectEnd(b, nil)
	return b
}

// A match waits until the client's tune version is the battle server's
// ("backup-data") and asks for it by name; any other version in the reply left
// the player without ship selection (2026-12-13).
func TestTuneReplyCarriesTheVersionAMatchAsksFor(t *testing.T) {
	useTempMmogPlayerStateDB(t)
	set := func(mode string) {
		loadTuneTestAccounts()
		tuneTestAccounts.mu.Lock()
		defer tuneTestAccounts.mu.Unlock()
		tuneTestAccounts.mode = map[string]string{adminTestPID: mode}
	}
	t.Cleanup(func() { set("") })
	for _, c := range []struct{ mode, everyone, requested, want string }{
		{"apply", "", "backup-data", "backup-data"},
		{"apply", "", "0.0.0", liveTuneVersion()},
		{"check", "", "0.0.0", "backup-data"},
		{"check", "", "backup-data", "backup-data"},
		{"", "1", "backup-data", "backup-data"},
		{"", "1", "0.0.0", liveTuneVersion()},
	} {
		set(c.mode)
		t.Setenv("DN_TUNE_SEND", c.everyone)
		ret := tuneDocumentOf(t, buildMmogTuneReplyFor(adminTestPID, tuneRequest(c.requested)))
		if v := ret.child("MetaData").child("Version").str; v != c.want {
			t.Errorf("mode %q, everyone %q, asked for %q: version %q, want %q", c.mode, c.everyone, c.requested, v, c.want)
		}
		for _, slot := range tuneApplySlotNames {
			if ret.child(slot) == nil || len(ret.child(slot).children) == 0 {
				t.Errorf("asked for %q: %s is empty; the client's own table would be wiped", c.requested, slot)
			}
		}
	}
	set("")
	t.Setenv("DN_TUNE_SEND", "")
	if rt := protocol.ExtractStringField(buildMmogTuneReplyFor(adminTestPID, tuneRequest("backup-data")), "RT"); rt != "YA_Tune" {
		t.Errorf("an ordinary account got %q", rt)
	}
}
