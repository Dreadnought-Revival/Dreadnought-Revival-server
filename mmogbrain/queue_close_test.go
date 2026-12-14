package main

import (
	"bytes"
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
)

// Closing the queue takes the waiting players out; queueing while it is
// closed is refused (queue_closed) and leaves no queue row; opening it
// brings queueing back.
func TestQueueClose(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	t.Cleanup(openQueue)
	const waiting, late = "11111111111111111111111111111111", "22222222222222222222222222222222"
	if _, err := database.Exec(`INSERT INTO queue_entries(id,user_id,game_mode) VALUES('q1',?,'TDM')`, waiting); err != nil {
		t.Fatal(err)
	}
	if n := closeQueue(""); n != 1 {
		t.Fatalf("closeQueue took out %d, want the 1 waiting player", n)
	}
	if closed, msg := queueClosedState(); !closed || msg != defaultQueueClosedMessage {
		t.Fatalf("state %v %q, want closed with the default message", closed, msg)
	}
	var left int
	_ = database.QueryRow(`SELECT COUNT(*) FROM queue_entries`).Scan(&left)
	if left != 0 {
		t.Errorf("%d queue rows left after closing", left)
	}

	resp := buildMmogEnterMatchmakingPayload("YA_EnterMatchmaking", late, realEnterMatchmakingRequest())
	if !bytes.Contains(resp, []byte("queue_closed")) {
		t.Errorf("queueing while closed was not refused: %q", resp)
	}
	_ = database.QueryRow(`SELECT COUNT(*) FROM queue_entries WHERE user_id=?`, late).Scan(&left)
	if left != 0 {
		t.Error("a queue row was written while the queue is closed")
	}

	openQueue()
	resp = buildMmogEnterMatchmakingPayload("YA_EnterMatchmaking", late, realEnterMatchmakingRequest())
	if !bytes.Contains(resp, protocol.AppendStringField(nil, "state", "waiting")) {
		t.Errorf("after opening, queueing did not work: %q", resp)
	}
}

// The game's own push: YA_QueueDisbanded with the player's PID and Reason 0
// (the "server is currently down" popup).
func TestQueueDisbandedPayload(t *testing.T) {
	const pid = "33333333333333333333333333333333"
	b := buildMmogQueueDisbandedPayload(pid, 0)
	if protocol.ExtractStringField(b, "RT") != "YA_QueueDisbanded" || protocol.ExtractStringField(b, "PID") != pid {
		t.Errorf("RT/PID wrong: %q", b)
	}
	if v, ok := protocol.ExtractInt32Field(b, "Reason"); !ok || v != 0 {
		t.Errorf("Reason %d (%v), want 0", v, ok)
	}
}
