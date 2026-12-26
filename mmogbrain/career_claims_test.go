package main

import (
	"encoding/binary"
	"strings"
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

func claimRequest(goal string, stage int32) []byte {
	b := protocol.AppendStringField(nil, "id", goal)
	return protocol.AppendInt32Field(b, "stage", stage)
}

func TestClaimCareerGoalStages(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "0123456789abcdef0123456789abcdef"
	setCredits(t, pid, 0)

	claim := func(goal string, stage int32) string {
		return string(buildMmogRequestResponsePayload("YA_ClaimCareerGoal", pid, claimRequest(goal, stage)))
	}
	// "Know the Ropes" (matches played): stage 0 = 1 match, 1000 credits.
	if r := claim("GOAL_MATCHES_PLAYED", 0); countWireStringField(r, "status", "stage not completed") != 1 {
		t.Fatalf("claim without a match: %q", r)
	}
	if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id,team,outcome,kills) VALUES('m1',?,1,'win',2)`, pid); err != nil {
		t.Fatal(err)
	}
	r := claim("GOAL_MATCHES_PLAYED", 0)
	// id and stage at the root (where the client reads them) and in result.
	if countWireStringField(r, "status", "ok") != 1 || countWireStringField(r, "id", "GOAL_MATCHES_PLAYED") != 2 ||
		countWireStringField(r, "stage", "0") != 2 || !strings.Contains(r, "rewardInfo") {
		t.Fatalf("first-match claim: %q", r)
	}
	if credits(t, pid) != 1000 {
		t.Errorf("credits %d after claiming the 1000-credit stage", credits(t, pid))
	}
	if r := claim("GOAL_MATCHES_PLAYED", 0); countWireStringField(r, "status", "stage already claimed") != 1 || credits(t, pid) != 1000 {
		t.Errorf("repeat claim: %q, credits %d", r, credits(t, pid))
	}
	if r := claim("GOAL_MATCHES_PLAYED", 1); countWireStringField(r, "status", "stage not completed") != 1 {
		t.Errorf("stage 1 with one match: %q", r)
	}
	if careerGoalClaimedStages(pid, "GOAL_MATCHES_PLAYED") != 1 {
		t.Errorf("claimed stages %d, want 1", careerGoalClaimedStages(pid, "GOAL_MATCHES_PLAYED"))
	}
	// The progression reply reports it, so the client's stage check agrees.
	var b []byte
	b, _ = appendCareerGoalProgress(b, nil, pid)
	// Only this goal and the helper UnlockAllModes have stage 0 claimed.
	goals := len(careerGoalsConfig())
	if n := countWireStringField(string(b), "claimed_stage", "0"); n != 2 {
		t.Errorf("claimed_stage 0 on %d goals, want 2", n)
	}
	if n := countWireStringField(string(b), "claimed_stage", "-1"); n != goals-2 {
		t.Errorf("claimed_stage -1 on %d goals, want %d", n, goals-2)
	}
	if r := claim("NO_SUCH_GOAL", 0); countWireStringField(r, "status", "unknown goal") != 1 {
		t.Errorf("unknown goal: %q", r)
	}
	// rewardInfo.freexp is assigned as the client's free XP balance: it must
	// be the balance, not the reward (a credit reward sent 0).
	if _, err := database.Exec(`UPDATE player_state SET free_xp=777 WHERE user_id=?`, pid); err != nil {
		t.Fatal(err)
	}
	if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id,team,outcome,kills) VALUES('m2',?,1,'win',2)`, pid); err != nil {
		t.Fatal(err)
	}
	if r := claim("GOAL_TUTORIAL", 0); countWireStringField(r, "freexp", "777") != 1 {
		t.Errorf("rewardInfo.freexp is not the balance: %q", r)
	}
	// ...and inside "result", where the client's handler looks (0x2A30549):
	// result's declared length runs to the end of the reply, rewardInfo in it.
	raw := claim("GOAL_TUTORIAL", 0)
	const open = "\x06result\x0c"
	at := strings.Index(raw, open)
	if at < 0 {
		t.Fatalf("no result object: %q", raw)
	}
	body := raw[at+len(open):]
	if size := int(binary.LittleEndian.Uint32([]byte(body[:4]))); size != len(body)-4 || !strings.Contains(body, "rewardInfo") {
		t.Errorf("rewardInfo is not inside result (length %d of %d): %q", size, len(body)-4, raw)
	}
}

// The client's own rule (0x547890): the stage after the last claimed one can
// be claimed once its amount is reached. Following it, every stage of a goal
// is claimed at its own target and pays its own reward, the last one included.
func TestClientClaimsEveryStageAtItsOwnTarget(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "0123456789abcdef0123456789abcdef"
	setCredits(t, pid, 0)
	const goalID = "GOAL_SHIPS_DESTROYED" // 5 -> 1500 credits, 25 -> 3000
	var goal careerGoal
	for _, g := range careerGoalsConfig() {
		if g.id == goalID {
			goal = g
		}
	}
	clientClaims := func() {
		next := careerGoalLastClaimedStage(pid, goalID) + 1
		if int(next) < len(goal.stages) && goal.stages[next].amountToComplete <= careerGoalProgressForPlayer(pid, goalID) {
			r := string(buildMmogRequestResponsePayload("YA_ClaimCareerGoal", pid, claimRequest(goalID, next)))
			if countWireStringField(r, "status", "ok") != 1 {
				t.Errorf("claim of stage %d: %q", next, r)
			}
		}
	}
	for _, step := range []struct {
		match       string
		kills, want int
	}{{"m1", 4, 0}, {"m2", 1, 1500}, {"m3", 19, 1500}, {"m4", 1, 4500}, {"m5", 50, 4500}} {
		if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id,team,outcome,kills) VALUES(?,?,1,'win',?)`, step.match, pid, step.kills); err != nil {
			t.Fatal(err)
		}
		clientClaims()
		if got := credits(t, pid); got != step.want {
			t.Errorf("after %s: %d credits, want %d", step.match, got, step.want)
		}
	}
}
