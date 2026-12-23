package main

import (
	"github.com/sirupsen/logrus"
)

// Chat and the Havoc HUD.
//
// Havoc is the one mode the client draws with its unfinished UMG HUD (game mode
// type 17). That HUD has no chat box: AYHUD hands every chat line, whatever its
// type, to the "Announcement" widget (0x14054E600 -> 0x14049A070). The line is
// shown for a duration the chat path always leaves at 0, which is "for ever"
// (UI_HUD_Announcement_PS4_WBP starts its closing timer only above 0), and its
// background, UI_HUD_HELPER_MessageBox, is not in the PC game, so it is a white
// box with white text over the player's ship until the match ends. Our own
// "A player is searching for ..." lines opened it in most Havoc matches
// (operator's screenshot and 17 client logs, 2026-12-23).
//
// So a player in a Havoc match is sent no chat. Lines from players are kept and
// delivered when the player is back in the hangar; Server lines are about that
// moment only and are dropped.

// havocChatKept is how many lines are kept for one player; older ones go first.
const havocChatKept = 50

// playersInHavoc are the players holding a slot in a running Havoc match. The
// slot goes when the client is back in the hangar (YA_LeaveMatchmaking).
func playersInHavoc() map[string]bool {
	return playersInBattleWhere(`AND m.game_mode='Havoc'`)
}

// sendChat sends one player-written chat line, or keeps it while the player is
// in Havoc. havoc is playersInHavoc(), read once per line by the caller.
func (p *socialPeer) sendChat(payload any, havoc map[string]bool) error {
	if havoc[squadPID(p.playerID)] {
		p.mu.Lock()
		p.heldChat = append(p.heldChat, payload)
		if n := len(p.heldChat) - havocChatKept; n > 0 {
			p.heldChat = append([]any(nil), p.heldChat[n:]...)
		}
		p.mu.Unlock()
		return nil
	}
	p.releaseHeldChat() // a match that ended without YA_LeaveMatchmaking
	return p.send(payload)
}

// releaseHeldChat delivers the kept lines, oldest first.
func (p *socialPeer) releaseHeldChat() {
	p.mu.Lock()
	held := p.heldChat
	p.heldChat = nil
	p.mu.Unlock()
	if len(held) == 0 {
		return
	}
	for _, payload := range held {
		_ = p.send(payload)
	}
	logrus.WithField("lines", len(held)).Info("chat: delivered the lines kept during a Havoc match")
}

// releaseHavocChat delivers a player's kept lines once they hold no Havoc slot.
func releaseHavocChat(pid string) {
	peer := socialHubInstance.peerFor(socialID(pid))
	if peer == nil || playersInHavoc()[squadPID(pid)] {
		return
	}
	peer.releaseHeldChat()
}
