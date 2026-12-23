package main

import (
	"testing"
	"time"
)

// A chat line in Havoc is a white box over the ship until the match ends, so a
// player in Havoc gets none: Server lines are dropped, what players write is
// delivered back in the hangar. Players in other modes are not affected.
func TestNoChatInsideHavoc(t *testing.T) {
	const havoc, tdm = "0123456789abcdef0123456789abcdef", "fedcba9876543210fedcba9876543210"
	database := useTempMmogPlayerStateDB(t)
	useCleanPlayerClocks(t)
	for _, q := range []string{
		`INSERT INTO matches(id,game_mode,map,status) VALUES('h1','Havoc','x','active'),('m1','TDM','x','active')`,
		`INSERT INTO match_slots(match_id,user_id) VALUES('h1','` + havoc + `'),('m1','` + tdm + `')`,
	} {
		if _, err := database.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	hub := socialTestHub(t)
	saved := socialHubInstance
	socialHubInstance = hub
	t.Cleanup(func() { socialHubInstance = saved })
	havocPeer, havocRead := socialTestPeer(t, hub, havoc)
	tdmPeer, tdmRead := socialTestPeer(t, hub, tdm)
	havocChat, tdmChat := chatOnly(pushLines(havocRead)), chatOnly(pushLines(tdmRead))

	if n := hub.serverLine("server line"); n != 1 {
		t.Errorf("Server line went to %d players, want 1 (not the one in Havoc)", n)
	}
	if err := serverLineTo(havocPeer, "message of the day"); err != nil {
		t.Fatal(err)
	}
	if got := nextChat(t, tdmChat); got != "server line" {
		t.Errorf("the player in TDM got %q", got)
	}

	for _, body := range []string{"first", "second"} {
		handleChatMethod(socialRequest{hub: hub, peer: tdmPeer, method: "chat.channel.message", params: map[string]any{
			"channel": defaultChatChannels[0], "message": body}})
		if got := nextChat(t, tdmChat); got != body {
			t.Errorf("the writer's own copy is %q, want %q", got, body)
		}
	}
	handleChatMethod(socialRequest{hub: hub, peer: tdmPeer, method: "chat.user.message", params: map[string]any{
		"recipient": dashedPlayerGUID(havoc), "message": "private"}})
	if !noChat(havocChat, 200*time.Millisecond) {
		t.Fatal("a chat line reached the player inside Havoc")
	}

	if err := releaseMatchSlots(database, havoc, []string{"h1"}); err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{"first", "second", "private"} {
		if got := nextChat(t, havocChat); got != want {
			t.Errorf("back in the hangar: got %q, want %q", got, want)
		}
	}
	if !noChat(havocChat, 200*time.Millisecond) {
		t.Error("a line was delivered twice, or a Server line was kept")
	}
}

// The kept lines are bounded, oldest dropped first, and a match that ended
// without the client's leave does not hold them for ever.
func TestHavocChatIsBounded(t *testing.T) {
	const pid = "0123456789abcdef0123456789abcdef"
	useTempMmogPlayerStateDB(t)
	hub := socialTestHub(t)
	peer, read := socialTestPeer(t, hub, pid)
	chat := chatOnly(pushLines(read))
	in := map[string]bool{pid: true}
	line := func(i int) any {
		return chatMessageNotice("chat.channel.message", defaultChatChannels[0], serverChatEntry(), string(rune('A'+i)))
	}
	for i := 0; i < havocChatKept+3; i++ {
		_ = peer.sendChat(line(i), in)
	}
	if len(peer.heldChat) != havocChatKept {
		t.Fatalf("kept %d lines, want %d", len(peer.heldChat), havocChatKept)
	}
	_ = peer.sendChat(line(0), nil)
	if got := nextChat(t, chat); got != string(rune('A'+3)) {
		t.Errorf("first delivered line is %q, want the oldest kept one", got)
	}
}

// chatOnly passes on the text of the chat lines and leaves out other pushes.
func chatOnly(in <-chan map[string]any) <-chan string {
	out := make(chan string, havocChatKept+8)
	go func() {
		defer close(out)
		for msg := range in {
			if typ, _ := msg["type"].(string); typ == "chat.channel.message" || typ == "chat.user.message" {
				data, _ := msg["data"].(map[string]any)
				text, _ := data["text"].(string)
				out <- text
			}
		}
	}()
	return out
}

func nextChat(t *testing.T, ch <-chan string) string {
	t.Helper()
	select {
	case s := <-ch:
		return s
	case <-time.After(2 * time.Second):
		t.Fatal("timed out waiting for a chat line")
		return ""
	}
}

func noChat(ch <-chan string, wait time.Duration) bool {
	select {
	case <-ch:
		return false
	case <-time.After(wait):
		return true
	}
}
