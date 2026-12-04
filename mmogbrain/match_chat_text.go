package main

import "strings"

// In-match chat arrives HTML-encoded. The game's in-match chat box (the match
// rooms "<match>.all" and "<match>-<team>.team", social.go joinMatchChannels)
// sends ' " < > as entities, and the same box shows a received line as plain
// text -- so every player saw "don&apos;t" and "&lt;3" (operator's Discord,
// 2026-12-03: "replaces some characters (single/double quotes, pointy
// brackets)... only affects in-game chat").
//
// Measured in chat_messages (the text exactly as each client sent it), last 14
// days: match rooms 20 of 1215 lines with entities (&apos; 39, &lt; 7, &gt; 3,
// &quot; 1), lobby rooms 0 of 374, where the same characters arrive plain
// ("it's", "isn't"). So the encoding is the in-match box's own, and decoding
// it here gives every in-match box a plain line.
//
// Only the five XML entities, decoded once: "&amp;lt;" (someone typing "&lt;")
// becomes "&lt;", not "<". GUESS: the box encodes "&" as "&amp;" like the
// others (no "&" or "&amp;" in the stored lines to check against); a lone "&"
// that arrives unencoded passes through unchanged either way.
var matchChatEntities = strings.NewReplacer(
	"&amp;", "&",
	"&lt;", "<",
	"&gt;", ">",
	"&quot;", `"`,
	"&apos;", "'",
)

// isMatchChatChannel reports whether a chat room is a match's (all or team).
func isMatchChatChannel(name string) bool {
	return strings.HasSuffix(name, ".all") || strings.HasSuffix(name, ".team")
}

// decodeMatchChatText turns the in-match chat box's entities back into the
// characters the player typed.
func decodeMatchChatText(s string) string {
	if !strings.Contains(s, "&") {
		return s
	}
	return matchChatEntities.Replace(s)
}
