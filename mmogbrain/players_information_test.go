package main

import (
	"bytes"
	"encoding/hex"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// playersInformationRequest is the client's request: "pids" as an array of
// unnamed 16-byte GUIDs (tag 0x02), as captured 2026-12-22.
func playersInformationRequest(t *testing.T, pids ...string) []byte {
	t.Helper()
	b := protocol.AppendStringField(nil, "RT", "YA_GetPlayersInformation")
	b, stack := protocol.AppendArrayStart(b, nil, "pids")
	for _, pid := range pids {
		raw, err := hex.DecodeString(pid)
		if err != nil || len(raw) != 16 {
			t.Fatalf("bad test pid %q", pid)
		}
		b = append(append(b, 0x00, 0x02), raw...)
	}
	b, _ = protocol.AppendObjectEnd(b, stack)
	return protocol.AppendRootEnd(b)
}

// A squad member's rank is only shown when the reply has an entry for them:
// every known player asked for must be answered, with their own values.
func TestPlayersInformationAnswersEveryRequestedPlayer(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	me, mate, friend := strings.Repeat("a1", 16), strings.Repeat("b2", 16), strings.Repeat("c3", 16)
	unknown, zero := strings.Repeat("d4", 16), strings.Repeat("00", 16)
	ladder := playerRankLadder()
	for pid, xp := range map[string]int32{me: 100, mate: ladder[7] + 1, friend: ladder[50] + 9} {
		mmogPlayerStateForPID(pid)
		if _, err := database.Exec(`UPDATE player_state SET current_xp=? WHERE user_id=?`, xp, pid); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := database.Exec(`INSERT INTO player_membership(user_id, expires_at) VALUES(?,?),(?,?)`,
		mate, time.Now().Unix()+3600, friend, time.Now().Unix()-3600); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`UPDATE player_fleets SET active=1 WHERE user_id=? AND fleet_type=3`, mate); err != nil {
		t.Fatal(err)
	}

	payload := buildMmogPlayersInformationPayload(me, playersInformationRequest(t, me, mate, friend, unknown, zero, mate))
	type entry struct{ rank, fleet, elite string }
	got := map[string]entry{}
	var id string
	for _, s := range protocol.Scalars(payload) {
		e := got[id]
		switch s.Name {
		case "ID":
			id = s.Str
			if _, dup := got[id]; dup {
				t.Errorf("player %s answered twice", id)
			}
			got[id] = entry{}
			continue
		case "Rank":
			e.rank = s.Str
		case "UnlockedFleetType":
			e.fleet = s.Str
		case "Elite":
			e.elite = strconv.FormatInt(s.Num, 10)
		default:
			continue
		}
		got[id] = e
	}
	if len(got) != 3 {
		t.Fatalf("%d entries, want the 3 known players: %v", len(got), got)
	}
	if e := got[me]; e.rank != "0" || e.elite != "0" {
		t.Errorf("requester: %+v, want rank 0, not elite", e)
	}
	if e := got[mate]; e != (entry{"7", "3", "1"}) {
		t.Errorf("squad member: %+v, want rank 7, fleet 3, elite", e)
	}
	if e := got[friend]; e.rank != "50" || e.elite != "0" {
		t.Errorf("friend: %+v, want rank 50, elite expired", e)
	}
	var n int
	if err := database.QueryRow(`SELECT COUNT(*) FROM player_state WHERE user_id IN (?,?)`, unknown, zero).Scan(&n); err != nil || n != 0 {
		t.Errorf("asking for an unknown player created %d account(s) (%v)", n, err)
	}
}

// The fleet in the reply is the one the player's own hangar unlocks.
func TestPlayersInformationFleetMatchesUnlockedFleets(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	pid := strings.Repeat("e5", 16)
	state := mmogPlayerStateForPID(pid)
	infos, err := loadPlayersInformation(database, []string{pid}, time.Now().Unix())
	if err != nil {
		t.Fatal(err)
	}
	if got, want := int(infos[pid].fleetType), customRoomFleetType(state, pid); got != want {
		t.Errorf("fleet type %d, the player's own screens say %d", got, want)
	}
	if infos[pid].displayInfo != state.displayInfo {
		t.Errorf("display info %q, want %q", infos[pid].displayInfo, state.displayInfo)
	}
}

// A request without ids is about the requester, as before.
func TestPlayersInformationWithoutIDsIsTheRequester(t *testing.T) {
	me := strings.Repeat("a1", 16)
	payload := buildMmogPlayersInformationPayload(me, protocol.AppendStringField(nil, "RT", "YA_GetPlayersInformation"))
	if !bytes.Contains(payload, protocol.AppendStringField(nil, "ID", me)) {
		t.Fatal("requester missing")
	}
}
