package main

import (
	"bytes"
	"net"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/sirupsen/logrus"
)

// Career progress was stale until a restart: the client asks for it once, at
// login (543 YA_GetCareerProgression to 542 YA_PlayerGet in the log of
// 2026-12-22, against 8911 YA_RefreshPlayerProfile), so nothing a match or a
// purchase added showed before the next one.
//
// It cannot simply be pushed: the reply arm hands the data to the parser only
// when the frame's request id is the pending one (compare 0x2A58550 of the
// reply id with mmog+0x3700, at 0x2A25AB7; parser 0x2A68F90 -> +0x4028). Only
// the request sender (0x2A40600) writes that slot, so a second reply under the
// same id is read again -- the way refreshPlayerFleets re-sends the fleets.
// GUESS: that the client's progression screen then shows the new numbers; NOT
// verified in a client.
type careerRefreshState struct {
	requestID   [16]byte
	requestType uint16
	// sent is what the client last got; nil until it asked.
	sent []byte
}

// careerRefreshTriggers are the client's own requests after which a goal's
// progress or claimed stage may have changed: back from a match, and the
// hangar actions that move the ship, module and contract counters.
var careerRefreshTriggers = map[string]bool{
	"YA_RefreshPlayerProfile": true,
	"YA_PurchaseItem":         true,
	"YA_UnlockItem":           true,
	"YA_ContractRemove":       true,
}

// refreshCareerProgress remembers the client's career request, and after one
// of the triggers answers it again if the progress has changed. It is called
// once per request, after the request's own reply.
func refreshCareerProgress(log *logrus.Logger, conn net.Conn, remote string, appEncoder *protocol.StreamCipher, encryptResponses bool, state *mmogConnState, requestName string, frame protocol.AppFrame) error {
	career := &state.career
	if requestName == "YA_GetCareerProgression" {
		career.requestID, career.requestType = frame.RequestID, frame.MsgType
		career.sent = buildMmogCareerProgressionPayload(state.playerPID)
		return nil
	}
	if !careerRefreshTriggers[requestName] || career.sent == nil {
		return nil
	}
	payload := buildMmogCareerProgressionPayload(state.playerPID)
	if bytes.Equal(payload, career.sent) {
		return nil
	}
	career.sent = payload
	response := protocol.BuildResponseFrame(career.requestID, career.requestType, payload)
	log.WithFields(logrus.Fields{"remote": remote, "pid": state.playerPID, "after": requestName}).
		Info("mmog: career progress sent again under the client's YA_GetCareerProgression request id")
	return writeMmogAppResponse(log, conn, remote, career.requestID, "YA_GetCareerProgression", response, appEncoder, encryptResponses, "career refresh failed", "sent YA_GetCareerProgression again")
}
