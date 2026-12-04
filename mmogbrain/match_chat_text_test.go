package main

import (
	"testing"
	"time"
)

func TestDecodeMatchChatText(t *testing.T) {
	for in, want := range map[string]string{
		"I don&apos;t know":   "I don't know",
		"&lt;3 u":             "<3 u",
		"&gt;_&lt;":           ">_<",
		"say &quot;gg&quot;":  `say "gg"`,
		"typed &amp;lt; here": "typed &lt; here", // decoded once, not twice
		"plain text, it's ok": "plain text, it's ok",
		"a & b":               "a & b",
	} {
		if got := decodeMatchChatText(in); got != want {
			t.Errorf("%q -> %q, want %q", in, got, want)
		}
	}
	for name, want := range map[string]bool{
		"m1.all": true, "m1-2.team": true, "dreadnought.global": false, "english.language": false, "abc.customroom": false,
	} {
		if got := isMatchChatChannel(name); got != want {
			t.Errorf("isMatchChatChannel(%q) = %v, want %v", name, got, want)
		}
	}
}

// A match line reaches the other players decoded; a lobby line is relayed as
// typed, entities and all.
func TestMatchChatLineIsDecodedLobbyLineIsNot(t *testing.T) {
	hub := socialTestHub(t)
	a, _ := socialTestPeer(t, hub, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")
	b, bRead := socialTestPeer(t, hub, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb")
	hub.joinMatchChannels(a.playerID, "m1", 1)
	hub.joinMatchChannels(b.playerID, "m1", 1)
	bCh := pushLines(bRead)
	next := func(channel string) string {
		t.Helper()
		deadline := time.After(2 * time.Second)
		for {
			select {
			case msg := <-bCh:
				data, _ := msg["data"].(map[string]any)
				if msg["type"] == "chat.channel.message" && data["channel"] == channel {
					s, _ := data["text"].(string)
					return s
				}
			case <-deadline:
				t.Fatalf("no line on %s", channel)
				return ""
			}
		}
	}
	handleChatMethod(socialRequest{method: "chat.channel.message", peer: a, hub: hub,
		params: map[string]any{"channel": "m1.all", "text": "I don&apos;t &lt;3 it"}})
	if got := next("m1.all"); got != "I don't <3 it" {
		t.Errorf("match line relayed as %q", got)
	}
	handleChatMethod(socialRequest{method: "chat.channel.message", peer: a, hub: hub,
		params: map[string]any{"channel": "dreadnought.global", "text": "R&amp;D"}})
	if got := next("dreadnought.global"); got != "R&amp;D" {
		t.Errorf("lobby line changed to %q", got)
	}
}
