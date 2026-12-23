package main

import (
	"testing"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/sirupsen/logrus"
)

// Career progress the client asked for at login goes out again, under that
// request's id, once it has changed -- and not otherwise.
func TestCareerProgressSentAgainWhenItChanges(t *testing.T) {
	database := useTempMmogPlayerStateDB(t)
	const pid = "00000000000000000000000000000004"
	if err := seedMmogPlayerState(database, pid); err != nil {
		t.Fatal(err)
	}
	conn := &captureConn{}
	state := &mmogConnState{playerPID: pid, loginResponseSent: true, playerGetResponded: true}
	ask := func(name string, id [16]byte) int {
		conn.Reset()
		req := protocol.AppendRootEnd(protocol.AppendStringField(nil, "RT", name))
		if err := processMmogAppFrames(logrus.New(), conn, "test-remote", []protocol.AppFrame{{MsgType: 0x0320, RequestID: id, Payload: req}}, nil, false, state); err != nil {
			t.Fatal(err)
		}
		frames, _ := protocol.ParseAppFrames(conn.Bytes())
		n := 0
		for _, f := range frames {
			if protocol.ExtractRequestName(f.Payload) == "YA_GetCareerProgression" && f.RequestID == syntheticRequestID(0xc1) {
				n++
			}
		}
		return n
	}
	if n := ask("YA_RefreshPlayerProfile", syntheticRequestID(0xc0)); n != 0 {
		t.Fatal("career progress sent although the client never asked")
	}
	if n := ask("YA_GetCareerProgression", syntheticRequestID(0xc1)); n != 1 {
		t.Fatalf("%d replies to the career request", n)
	}
	if n := ask("YA_RefreshPlayerProfile", syntheticRequestID(0xc2)); n != 0 {
		t.Error("unchanged career progress sent again")
	}
	if _, err := database.Exec(`INSERT INTO battle_results(match_id,user_id,outcome,kills) VALUES('m1',?,'win',7)`, pid); err != nil {
		t.Fatal(err)
	}
	if n := ask("YA_RefreshPlayerProfile", syntheticRequestID(0xc3)); n != 1 {
		t.Errorf("career progress after a match sent %d times, want 1", n)
	}
}
