package main

import (
	"encoding/json"
	"net/http"
	"sync"
	"time"

	"github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain/protocol"
	"github.com/sirupsen/logrus"
)

// Closing the queue for an update (operator request 2026-12-13): no new
// matches start, players waiting are taken out of the queue, and anyone who
// queues while it is closed is turned away -- each told why, so that the
// running matches end and the restart comes sooner.
//
// What a player sees (from the game's own code):
//   - YA_LeftQueue (buildMmogLeftQueuePayload): the client's search state
//     goes back to Idle (OnLeftMatchmakingQueue, interface +0x2590).
//   - YA_QueueDisbanded with Reason 0: the game's popup "Matchmaking -- The
//     server is currently down. Please try again later."
//     (UI_MatchmakingQueueDisbandedHeader / ..GameModeUnavailable). Handler
//     0x142A3A7D0 reads PID (compared with the player's own, +0x3898) and
//     Reason (1 = "event expired", above 1 "unknown reason"); the popup is
//     0x4BACB0, bound to interface +0x2550.
//   - a Server line in chat with the operator's message.
//
// In memory only: a restart opens the queue again (that is what it was
// closed for). The restart-when-idle wait closes it when "hold" is ticked.
const defaultQueueClosedMessage = "A server update is about to be installed. Matchmaking is closed for a few minutes."

var queueClosed struct {
	mu      sync.RWMutex
	closed  bool
	message string
	since   time.Time
}

// queueClosedState reports whether the queue is closed, and the message.
func queueClosedState() (bool, string) {
	queueClosed.mu.RLock()
	defer queueClosed.mu.RUnlock()
	return queueClosed.closed, queueClosed.message
}

// closeQueue closes the queue: no new matches, every waiting player taken
// out and told. It returns how many were taken out.
func closeQueue(message string) int {
	if message == "" {
		message = defaultQueueClosedMessage
	}
	queueClosed.mu.Lock()
	queueClosed.closed, queueClosed.message = true, message
	if queueClosed.since.IsZero() {
		queueClosed.since = time.Now().UTC()
	}
	queueClosed.mu.Unlock()
	if activeMatchmaker != nil {
		activeMatchmaker.SetHold(true)
	}
	database := currentMmogPlayerStateDB()
	if database == nil {
		return 0
	}
	var pids []string
	parties := map[string]bool{}
	if rows, err := database.Query(`SELECT user_id, party_id FROM queue_entries WHERE status='waiting'`); err == nil {
		seen := map[string]bool{}
		for rows.Next() {
			var pid, party string
			if rows.Scan(&pid, &party) != nil {
				continue
			}
			if party != "" {
				parties[party] = true
			}
			if !seen[pid] {
				seen[pid] = true
				pids = append(pids, pid)
			}
		}
		_ = rows.Close()
	}
	if _, err := database.Exec(`DELETE FROM queue_entries WHERE status='waiting'`); err != nil {
		logrus.WithError(err).Warn("queue closed: could not empty the queue")
	}
	squadHubInstance.searchesClosed(parties)
	for _, pid := range pids {
		tellQueueClosed(pid, true)
	}
	logrus.WithFields(logrus.Fields{"taken_out": len(pids), "message": message}).Warn("queue closed")
	return len(pids)
}

// openQueue opens it again.
func openQueue() {
	queueClosed.mu.Lock()
	was := queueClosed.closed
	queueClosed.closed, queueClosed.message, queueClosed.since = false, "", time.Time{}
	queueClosed.mu.Unlock()
	if activeMatchmaker != nil {
		activeMatchmaker.SetHold(false)
	}
	if was {
		logrus.Warn("queue opened")
	}
}

// tellQueueClosed tells one player the queue is closed: out of the search
// (leftQueue: a player who was waiting; one turned away at the door gets the
// refusal reply, which ends the search itself), the game's popup, and the
// operator's message in chat.
func tellQueueClosed(pid string, leftQueue bool) {
	_, message := queueClosedState()
	if leftQueue {
		squadHubInstance.push(pid, buildMmogLeftQueuePayload(pid))
	}
	squadHubInstance.push(pid, buildMmogQueueDisbandedPayload(pid, 0))
	if peer := socialHubInstance.peerFor(normalizedPlayerStatePID(pid)); peer != nil && message != "" {
		go func() { _ = serverLineTo(peer, message) }()
	}
}

// buildMmogQueueDisbandedPayload is YA_QueueDisbanded: PID and Reason (0 =
// game mode unavailable, the "server is currently down" popup; 1 = event
// expired). Both at the root and inside "result", as YA_LeftQueue sends
// them: which of the two the dispatcher reads is not established.
func buildMmogQueueDisbandedPayload(playerPID string, reason int32) []byte {
	pid := normalizedPlayerStatePID(playerPID)
	var b []byte
	var stack []int
	b = protocol.AppendStringField(b, "RT", "YA_QueueDisbanded")
	b = protocol.AppendStringField(b, "PID", pid)
	b = protocol.AppendInt32Field(b, "Reason", reason)
	b, stack = protocol.AppendObjectStart(b, stack, "result")
	b = protocol.AppendStringField(b, fieldStatus, "ok")
	b = protocol.AppendStringField(b, "PID", pid)
	b = protocol.AppendInt32Field(b, "Reason", reason)
	b, _ = protocol.AppendObjectEnd(b, stack)
	return b
}

// --- dashboard (Queue page) -----------------------------------------------------

func queueClosedJSON() map[string]any {
	queueClosed.mu.RLock()
	defer queueClosed.mu.RUnlock()
	out := map[string]any{"closed": queueClosed.closed, "message": queueClosed.message, "default_message": defaultQueueClosedMessage}
	if queueClosed.closed {
		out["since"] = queueClosed.since.Format(time.RFC3339)
	}
	return out
}

func adminAPIQueueClose(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Message string `json:"message"`
	}
	if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, 4096)).Decode(&req); err != nil {
		writeAdminError(w, http.StatusBadRequest, "invalid body")
		return
	}
	message, why := cleanServerMessage(req.Message)
	if why != "" {
		writeAdminError(w, http.StatusBadRequest, why)
		return
	}
	n := closeQueue(message)
	adminAudit(currentMmogPlayerStateDB(), r, "queue closed", "", map[string]any{"message": message, "taken_out": n})
	out := queueClosedJSON()
	out["taken_out"] = n
	writeAdminJSON(w, out)
}

func adminAPIQueueOpen(w http.ResponseWriter, r *http.Request) {
	openQueue()
	adminAudit(currentMmogPlayerStateDB(), r, "queue opened", "", nil)
	writeAdminJSON(w, queueClosedJSON())
}
