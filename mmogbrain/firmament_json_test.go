package main

import (
	"bytes"
	"strings"
	"testing"
	"time"
)

func TestFirmamentJSONKeepsAngleBracketsAndAmpersands(t *testing.T) {
	got, err := firmamentJSON(map[string]any{"text": `<3 & >_< say "hi"`})
	if err != nil {
		t.Fatal(err)
	}
	if want := `{"text":"<3 & >_< say \"hi\""}`; string(got) != want {
		t.Fatalf("got %s, want %s", got, want)
	}
}

// On the wire, a chat line carries < > & as themselves: the client does not
// decode < (player screenshot 2026-12-11: "<" and ">" in the
// in-match chat box).
func TestChatLineOnTheWireHasNoUnicodeEscapes(t *testing.T) {
	hub := socialTestHub(t)
	a, _ := socialTestPeer(t, hub, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa")
	b, bRead := socialTestPeer(t, hub, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb")
	hub.joinMatchChannels(a.playerID, "m1", 1)
	hub.joinMatchChannels(b.playerID, "m1", 1)
	lines := make(chan []byte, 32)
	go func() {
		for {
			line, err := bRead.ReadBytes('\n')
			if err != nil {
				close(lines)
				return
			}
			lines <- line
		}
	}()
	handleChatMethod(socialRequest{method: "chat.channel.message", peer: a, hub: hub,
		params: map[string]any{"channel": "m1.all", "text": "&lt;3 R&amp;D &gt;_&lt;"}})
	deadline := time.After(2 * time.Second)
	for {
		select {
		case line, ok := <-lines:
			if !ok {
				t.Fatal("connection closed before the chat line")
			}
			if !bytes.Contains(line, []byte("chat.channel.message")) {
				continue
			}
			if bytes.Contains(line, []byte(`\u00`)) {
				t.Fatalf("chat line on the wire has \\u escapes: %s", line)
			}
			if !strings.Contains(string(line), "<3 R&D >_<") {
				t.Fatalf("chat line on the wire: %s, want the text <3 R&D >_<", line)
			}
			return
		case <-deadline:
			t.Fatal("no chat line")
		}
	}
}
