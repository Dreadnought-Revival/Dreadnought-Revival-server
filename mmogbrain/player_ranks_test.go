package main

import "testing"

func TestSyncPlayerRanks(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	ladder := playerRankLadder()
	if top := ladder[len(ladder)-1]; top != 2890000 {
		t.Fatalf("top rank at %d XP, want 2890000", top)
	}
	xp := map[string]int32{
		"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa": 0,
		"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb": 222126,
		"cccccccccccccccccccccccccccccccc": 5000000, // past the last rank
	}
	for pid, total := range xp {
		if err := seedMmogPlayerState(database, pid); err != nil {
			t.Fatal(err)
		}
		if _, err := database.Exec(`UPDATE player_state SET current_xp=?, current_rank=44, rank_xp=7, updated_at='2026-01-02 03:04:05' WHERE user_id=?`, total, pid); err != nil {
			t.Fatal(err)
		}
	}
	if n, err := syncPlayerRanks(database); err != nil || n != len(xp) {
		t.Fatalf("changed %d (%v), want %d", n, err, len(xp))
	}
	for pid, total := range xp {
		var gotXP, rank, into int32
		var seen string
		if err := database.QueryRow(`SELECT current_xp, current_rank, rank_xp, updated_at FROM player_state WHERE user_id=?`, pid).Scan(&gotXP, &rank, &into, &seen); err != nil {
			t.Fatal(err)
		}
		if gotXP != total || seen != "2026-01-02 03:04:05" {
			t.Errorf("%d XP: now %d XP, updated_at %s; neither may change", total, gotXP, seen)
		}
		if pos := clientRankPosition(total); min(rank-1, playerRankCount-1) != pos {
			t.Errorf("%d XP: stored rank %d, the client shows position %d", total, rank, pos)
		}
	}
	if n, err := syncPlayerRanks(database); err != nil || n != 0 {
		t.Errorf("second run changed %d (%v), want 0", n, err)
	}
}
