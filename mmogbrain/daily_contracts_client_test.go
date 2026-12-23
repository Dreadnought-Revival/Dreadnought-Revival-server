package main

import (
	"bytes"
	"database/sql"
	"net/http"
	"net/http/httptest"
	"slices"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// listedSlots are the slots of the contracts a client payload lists.
func listedSlots(t *testing.T, payload []byte, array string) []int {
	t.Helper()
	list := extractNamedMmogArray(t, payload, array)
	var slots []int
	for _, c := range readContractState(currentMmogPlayerStateDB(), contractTestPID).entries {
		if bytes.Contains(list, protocol.AppendStringField(nil, "eid", strconv.FormatInt(c.entryID, 10))) {
			slots = append(slots, c.slot)
		}
	}
	return slots
}

func grantElite(t *testing.T, database *sql.DB) {
	t.Helper()
	tx, err := database.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := extendMembershipTx(tx, contractTestPID, 30, int32(time.Now().Unix())); err != nil {
		t.Fatal(err)
	}
	if err := tx.Commit(); err != nil {
		t.Fatal(err)
	}
}

// The client calls the fourth LISTED contract the elite one, so without Elite
// the elite slot must not be listed: after a base claim it sat in a base
// position, looking normal and never counting.
func TestEliteContractOnlyListedWithElite(t *testing.T) {
	database := contractTestDB(t)
	setContracts(t, database, time.Now(), "YMPQ_CompleteMatches", "YMPQ_WinMatchesTER", "YMPQ_Kills", "YMPQ_WinMatches")
	check := func(when string, want ...int) {
		t.Helper()
		push := listedSlots(t, buildMmogContractRefreshPush(contractTestPID), "Contracts")
		login := listedSlots(t, buildMmogPlayerGetPayload(contractTestPID), "Quests")
		if !slices.Equal(push, want) || !slices.Equal(login, want) {
			t.Errorf("%s: push lists slots %v, login %v, want %v", when, push, login, want)
		}
	}
	check("no Elite", 0, 1, 2)

	claim := contractBySlot(t, 0).entryID
	req := protocol.AppendStringField(nil, "EntryID", strconv.FormatInt(claim, 10))
	reply := buildMmogContractRemovePayload(contractTestPID, protocol.AppendRootEnd(req))
	if got := listedSlots(t, reply, "Contracts"); !slices.Equal(got, []int{1, 2}) {
		t.Errorf("claim reply lists slots %v, want 1 2", got)
	}
	check("after a base claim", 1, 2)

	grantElite(t, database)
	check("Elite bought", 1, 2, 3)
	if _, err := database.Exec(`UPDATE player_membership SET expires_at=1 WHERE user_id=?`, contractTestPID); err != nil {
		t.Fatal(err)
	}
	check("Elite ran out", 1, 2)

	// Finished while Elite, not yet claimed: it stays claimable.
	if _, err := database.Exec(`UPDATE player_daily_contracts SET state='completed', progress=target WHERE entry_id=?`,
		contractBySlot(t, 3).entryID); err != nil {
		t.Fatal(err)
	}
	check("completed elite contract, Elite ran out", 1, 2, 3)
	if ok, credits, _ := removeDailyContract(contractTestPID, contractBySlot(t, 3).entryID); !ok || credits <= 0 {
		t.Errorf("claiming it: ok %v, credits %d", ok, credits)
	}
}

func reportContractMatch(t *testing.T, match string) {
	t.Helper()
	req := httptest.NewRequest(http.MethodGet, "/battle/result?match="+match+"&pid="+contractTestPID+"&team=2&final=2&kills=0", nil)
	req.RemoteAddr = "127.0.0.1:5000"
	rec := httptest.NewRecorder()
	battleResultHandler(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("result %s: %d %q", match, rec.Code, rec.Body.String())
	}
}

// A custom room match moves no contract; a second round ("-r2") of a queued
// match counts, its mode included, and is due for the hangar resend.
func TestContractsCustomMatchAndSecondRound(t *testing.T) {
	database := contractTestDB(t)
	contractProgressAt.Delete(contractTestPID)
	t.Cleanup(func() { contractProgressAt.Delete(contractTestPID) })
	for _, q := range []string{
		`INSERT INTO matches(id,game_mode,map,battle_match_id,custom) VALUES('c1','TER','x','dn-custom',1)`,
		`INSERT INTO matches(id,game_mode,map,battle_match_id,custom) VALUES('q1','TER','x','dn-queued',0)`,
	} {
		if _, err := database.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	setContracts(t, database, time.Now(), "YMPQ_CompleteMatches", "YMPQ_WinMatchesTER")

	reportContractMatch(t, "dn-custom")
	reportContractMatch(t, "dn-custom-r2")
	if a, b := contractBySlot(t, 0), contractBySlot(t, 1); a.progress != 0 || b.progress != 0 {
		t.Errorf("a custom match counted: %+v %+v", a, b)
	}
	if contractResendDue(contractTestPID, time.Now()) {
		t.Error("resend due after a custom match")
	}

	reportContractMatch(t, "dn-queued-r2")
	if a, b := contractBySlot(t, 0), contractBySlot(t, 1); a.progress != 1 || b.progress != 1 {
		t.Errorf("second round did not count for both: %+v %+v", a, b)
	}
	now := time.Now()
	if !contractResendDue(contractTestPID, now) {
		t.Error("no resend due after a counted match")
	}
	if contractResendDue(contractTestPID, now.Add(contractResendWindow)) {
		t.Error("resend still due after the window")
	}
}

// The card shows credits only (issue #17), so a claim says the GP it paid in a
// Server line; with the GP setting at 0 there is none.
func TestContractClaimAnnouncesGP(t *testing.T) {
	database := contractTestDB(t)
	useCleanPlayerClocks(t)
	savedSquads, savedHub := squadHubInstance, socialHubInstance
	squadHubInstance, socialHubInstance = newSquadHub(), socialTestHub(t)
	t.Cleanup(func() { squadHubInstance, socialHubInstance = savedSquads, savedHub })
	squadHubInstance.connected(contractTestPID)
	socialTestPeer(t, socialHubInstance, socialID(contractTestPID))

	setContracts(t, database, time.Now(), "YMPQ_CompleteMatches", "YMPQ_Kills")
	if _, err := database.Exec(`UPDATE player_daily_contracts SET state='completed', progress=target WHERE user_id=?`, contractTestPID); err != nil {
		t.Fatal(err)
	}
	claimLines := func(slot int) []string {
		_ = squadHubInstance.drainPushes(contractTestPID)
		req := protocol.AppendStringField(nil, "EntryID", strconv.FormatInt(contractBySlot(t, slot).entryID, 10))
		buildMmogContractRemovePayload(contractTestPID, protocol.AppendRootEnd(req))
		var lines []string
		for _, p := range squadHubInstance.drainPushes(contractTestPID) {
			if protocol.FirstStringField(p, "RT") == "YA_Chat" {
				lines = append(lines, protocol.FirstStringField(p, "text"))
			}
		}
		return lines
	}
	want := contractGPLine(defaultContractGPReward)
	if lines := claimLines(0); len(lines) != 1 || !strings.HasSuffix(lines[0], want) {
		t.Errorf("claim lines %q, want one ending %q", lines, want)
	}
	economySettings.contractGPReward.Store(0)
	if lines := claimLines(1); len(lines) != 0 {
		t.Errorf("claim lines with no GP: %q", lines)
	}
}
